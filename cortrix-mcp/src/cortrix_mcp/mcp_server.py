"""Cortrix-specific behavior layered on the official SDK v2 ``MCPServer``."""

from __future__ import annotations

import inspect
from difflib import get_close_matches
from functools import wraps
from typing import Any, Callable, Optional

from mcp import MCPError
from mcp.server.mcpserver import MCPServer
from mcp.types import CallToolResult, Tool, ToolAnnotations

from .errors import (
    TOOL_ERROR_TABLE,
    CortrixToolError,
    internal_tool_error,
    tool_error,
    tool_error_result,
)


def _tool_error_result_with_context(error: CortrixToolError, tool_name: str) -> CallToolResult:
    if error.is_adapter_error and error.data["code"] in {
        "CX_ERR_MCP_BACKEND_TIMEOUT",
        "CX_ERR_MCP_BACKEND_UNAVAILABLE",
        "CX_ERR_MCP_SCHEMA_VALIDATION_FAIL",
    }:
        error.data["structured_data"].setdefault("tool_name", tool_name)
    return tool_error_result(error)


def _find_validation_error(error: BaseException) -> Any | None:
    """Find the SDK's validation cause without importing Pydantic."""
    current: Optional[BaseException] = error
    while current is not None:
        if current.__class__.__name__ == "ValidationError":
            return current
        current = current.__cause__
    return None


def _unknown_argument_error(tool: Tool, arguments: dict[str, Any]) -> CortrixToolError | None:
    properties = tool.input_schema.get("properties", {})
    unknown = [name for name in arguments if name not in properties]
    if not unknown:
        return None

    accepted = list(properties)
    required = set(tool.input_schema.get("required", []))
    validation_errors = []
    details = []
    for name in unknown:
        entry = {"field": name, "problem": "unknown argument"}
        # Escape control characters in the message while preserving the structured field name.
        detail = f"unknown argument `{repr(name)[1:-1]}`"
        matches = get_close_matches(name, accepted, n=1)
        if matches:
            entry["did_you_mean"] = matches[0]
            detail += f" (did you mean `{matches[0]}`?)"
        validation_errors.append(entry)
        details.append(detail)

    labels = [f"{name} (required)" if name in required else name for name in accepted]
    usage = f"accepts: {', '.join(labels)}" if labels else "accepts no arguments"
    code = "CX_ERR_MCP_SCHEMA_VALIDATION_FAIL"
    message = f"{TOOL_ERROR_TABLE[code]['message']}: {', '.join(details)}. {tool.name} {usage}"
    return tool_error(
        code,
        message=message,
        structured_data={
            "tool": tool.name,
            "tool_name": tool.name,
            "validation_errors": validation_errors,
            "accepted_arguments": accepted,
        },
    )


# The tools that leave the store unchanged. In read-only mode only these are registered.
READ_ONLY_TOOLS = frozenset({
    "cortrix_health", "cortrix_query", "cortrix_list_documents", "cortrix_list_namespaces",
    "cortrix_memory_search", "cortrix_list_interactions", "cortrix_document_status",
    "cortrix_list_watchers", "cortrix_cross_ns_query", "cortrix_memory_search_filter",
    "cortrix_memory_get_audit", "cortrix_list_operations", "cortrix_memory_list",
    "cortrix_task_status", "cortrix_query_explain", "cortrix_find_documents",
})


# Tools that delete, overwrite, supersede or cancel existing state. MCP clients use the
# readOnlyHint and destructiveHint annotations to decide which calls need the user's
# confirmation, so each tool is classified here: read-only, destructive, or additive
# (adds new state only). A tool counts as destructive when anything the call starts can
# remove or invalidate existing state: adding a watcher runs an initial scan that deletes
# documents whose files are gone, and logging an interaction can queue memory extraction,
# which may invalidate a contradicted older memory.
DESTRUCTIVE_TOOLS = frozenset({
    "cortrix_memory_invalidate", "cortrix_memory_revoke_fact", "cortrix_memory_edit",
    "cortrix_cancel_task", "cortrix_upload", "cortrix_async_upload", "cortrix_batch_submit",
    "cortrix_admin_db_import_run", "cortrix_memory_opt_out", "cortrix_memory_extract",
    "cortrix_memory_extract_trigger", "cortrix_add_watcher", "cortrix_log_interaction",
})

# Write tools that only add new state. Every registered tool must be in exactly one set.
ADDITIVE_TOOLS = frozenset({
    "cortrix_create_namespace", "cortrix_memory_create", "cortrix_admin_db_credential_register",
})


def _annotations_for(tool_name: str) -> ToolAnnotations:
    """Return the MCP annotations for a tool; an unclassified tool is treated as destructive."""
    if tool_name in READ_ONLY_TOOLS:
        return ToolAnnotations(read_only_hint=True)
    if tool_name in ADDITIVE_TOOLS:
        return ToolAnnotations(read_only_hint=False, destructive_hint=False)
    return ToolAnnotations(read_only_hint=False, destructive_hint=True)


def _expected_type(schema: dict[str, Any]) -> str | None:
    kind = schema.get("type")
    if not isinstance(kind, str):
        return None
    if kind == "array":
        items = schema.get("items")
        if isinstance(items, dict) and isinstance(items.get("type"), str):
            return f"array of {items['type']}"
    return kind


async def _validation_failure(
    server: CortrixMCPServer, name: str, validation_error: Any,
) -> CortrixToolError:
    errors = validation_error.errors(include_url=False, include_context=False, include_input=False)
    entries = []
    details = []
    properties = None
    for error in errors[:10]:
        location = error["loc"]
        field = "".join(
            f"[{part}]" if isinstance(part, int) else f".{part}" for part in location
        ).removeprefix(".")
        if error["type"] == "missing" and len(location) == 1:
            if properties is None:
                properties = next(
                    (tool.input_schema.get("properties", {})
                     for tool in await server.list_tools() if tool.name == name),
                    {},
                )
            problem = "missing required argument"
            entry = {"field": field, "problem": problem}
            detail = f"{problem} `{field}`"
            expected = _expected_type(properties.get(field, {}))
            if expected is not None:
                entry["expected"] = expected
                detail += f" ({expected})"
        else:
            problem = error["msg"]
            entry = {"field": field, "problem": problem}
            detail = f"`{field}`: {problem}"
        entries.append(entry)
        details.append(detail)

    structured_data = {"tool": name, "tool_name": name, "validation_errors": entries}
    omitted = len(errors) - len(entries)
    if omitted:
        structured_data["validation_errors_omitted"] = omitted
        details.append(f"and {omitted} more")
    return tool_error(
        "CX_ERR_MCP_SCHEMA_VALIDATION_FAIL",
        message="Tool input schema validation failed: " + "; ".join(details),
        structured_data=structured_data,
    )


class CortrixMCPServer(MCPServer):
    """MCPServer that preserves the Cortrix model-visible error contract.

    With ``read_only=True`` the server registers only the tools in ``READ_ONLY_TOOLS``;
    the others are never advertised to the client, so an agent in a question-answering
    session cannot upload documents or change namespaces, watchers, interactions,
    tasks, memory or database imports.
    """

    def __init__(self, *args: Any, read_only: bool = False, **kwargs: Any) -> None:
        super().__init__(*args, **kwargs)
        self.read_only = read_only

    def tool(
        self,
        name: str | None = None,
        title: str | None = None,
        description: str | None = None,
        annotations: ToolAnnotations | None = None,
        icons: list[Any] | None = None,
        meta: dict[str, Any] | None = None,
        structured_output: bool | None = None,
    ) -> Callable[[Callable[..., Any]], Callable[..., Any]]:
        """Register a tool and translate internal failures at the tool boundary.

        In read-only mode a tool outside ``READ_ONLY_TOOLS`` is returned unregistered.
        When the caller passes no annotations, they come from the tool's classification.
        """

        def decorator(function: Callable[..., Any]) -> Callable[..., Any]:
            tool_name = name or function.__name__
            if self.read_only and tool_name not in READ_ONLY_TOOLS:
                return function
            register = super(CortrixMCPServer, self).tool(
                name=name,
                title=title,
                # Python 3.13+ strips docstring indentation at compile time and older
                # versions do not; cleandoc makes the description identical on all of them.
                description=description
                if description is not None
                else (inspect.cleandoc(function.__doc__) if function.__doc__ else None),
                annotations=annotations if annotations is not None else _annotations_for(tool_name),
                icons=icons,
                meta=meta,
                # Preserve the v1 success wire shape: JSON text content without a
                # newly inferred outputSchema or structuredContent field.
                structured_output=False if structured_output is None else structured_output,
            )
            if inspect.iscoroutinefunction(function):

                @wraps(function)
                async def async_wrapper(*args: Any, **kwargs: Any) -> Any:
                    try:
                        return await function(*args, **kwargs)
                    except CortrixToolError as error:
                        return _tool_error_result_with_context(error, tool_name)

                wrapped = async_wrapper
            else:

                @wraps(function)
                def sync_wrapper(*args: Any, **kwargs: Any) -> Any:
                    try:
                        return function(*args, **kwargs)
                    except CortrixToolError as error:
                        return _tool_error_result_with_context(error, tool_name)

                wrapped = sync_wrapper

            return register(wrapped)

        return decorator

    async def call_tool(
        self,
        name: str,
        arguments: dict[str, Any],
        context: Any = None,
    ) -> CallToolResult:
        """Call a tool while keeping tool and protocol failures in separate layers."""
        try:
            if arguments:
                tool = next((tool for tool in await self.list_tools() if tool.name == name), None)
                if tool is not None:
                    failure = _unknown_argument_error(tool, arguments)
                    if failure is not None:
                        return tool_error_result(failure)
            return await super().call_tool(name, arguments, context)
        except MCPError:
            # SDK protocol errors must remain host-visible JSON-RPC failures.
            raise
        except Exception as error:
            validation_error = _find_validation_error(error)
            if validation_error is not None:
                failure = await _validation_failure(self, name, validation_error)
            elif "Unknown tool:" in str(error):
                failure = tool_error(
                    "CX_ERR_MCP_TOOL_NOT_FOUND",
                    structured_data={"tool": name, "tool_name": name},
                )
            else:
                failure = internal_tool_error()
            return tool_error_result(failure)
