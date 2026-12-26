"""Create and run the server on MCP SDK 1.x (FastMCP) and 2.x (MCPServer).

The HTTP address is a constructor argument in 1.x and a ``run()`` argument in 2.x.
"""

from __future__ import annotations as _annotations

from mcp.types import ToolAnnotations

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


__all__ = ["Server", "SDK_VARIANT", "ToolError", "annotations", "create_server", "run"]
