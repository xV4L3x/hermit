"""Create and run the server on MCP SDK 1.x (FastMCP) and 2.x (MCPServer).

The HTTP address is a constructor argument in 1.x and a ``run()`` argument in 2.x.
"""

from __future__ import annotations as _annotations

from mcp.types import ToolAnnotations
from pydantic import ConfigDict, model_validator

try:  # mcp >= 2
    from mcp.server.mcpserver import MCPServer as Server
    from mcp.server.mcpserver.exceptions import ToolError

    SDK_VARIANT = "mcp>=2 (MCPServer)"

    def create_server(name: str, version: str, instructions: str,
                      host: str, port: int) -> Server:
        return Server(name=name, version=version, instructions=instructions)

    def run(server: Server, transport: str, host: str, port: int) -> None:
        if transport == "stdio":
            server.run(transport=transport)
        else:
            server.run(transport=transport, host=host, port=port)

except ImportError:  # mcp < 2
    from mcp.server.fastmcp import FastMCP as Server  # type: ignore[no-redef]
    from mcp.server.fastmcp.exceptions import ToolError  # type: ignore[no-redef]

    SDK_VARIANT = "mcp<2 (FastMCP)"

    def create_server(name: str, version: str, instructions: str,
                      host: str, port: int) -> Server:
        server = Server(name=name, instructions=instructions, host=host, port=port)
        # FastMCP has no version argument and would report the SDK's own version.
        server._mcp_server.version = version
        return server

    def run(server: Server, transport: str, host: str, port: int) -> None:
        server.run(transport=transport)


def annotations(*, read_only: bool, destructive: bool = False) -> ToolAnnotations:
    """What a client may show or ask before a call. No tool reaches the network."""
    return ToolAnnotations(readOnlyHint=read_only, destructiveHint=destructive,
                           openWorldHint=False)


def refuse_unknown_arguments(server: Server) -> None:
    """Make every tool fail on an argument it does not have. The SDK drops it, and the
    answer then looks right: a list that is not filtered, or another file."""
    for tool in server._tool_manager.list_tools():
        known = list(tool.parameters.get("properties", {}))

        def check(cls, data, name=tool.name, known=known):
            unknown = [k for k in data if k not in known] if isinstance(data, dict) else []
            if unknown:
                raise ValueError(f"{name} has no argument {', '.join(map(repr, unknown))}. "
                                 f"It takes: {', '.join(known) or 'none'}")
            return data

        model = tool.fn_metadata.arg_model
        tool.fn_metadata.arg_model = type(model.__name__, (model,), {
            "__module__": model.__module__, "model_config": ConfigDict(extra="forbid"),
            "refuse_unknown": model_validator(mode="before")(classmethod(check))})
        tool.parameters["additionalProperties"] = False  # for the clients that check first


__all__ = ["Server", "SDK_VARIANT", "ToolError", "annotations", "create_server",
           "refuse_unknown_arguments", "run"]
