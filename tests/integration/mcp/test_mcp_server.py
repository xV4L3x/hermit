"""MCP server on ``hello.hbc``: tools, resources and prompts in-process, then the
stdio, HTTP and SSE transports in a subprocess, and the command line."""

import asyncio
import contextlib
import http.client
import json
import os
import socket
import subprocess
import sys
import time
from pathlib import Path

import pytest

import hermit_mcp.session as session_mod
from cli._version import __version__
from hermit_mcp._sdk import ToolError
from hermit_mcp._sdk import ToolError
from hermit_mcp.server import build_server

REPO_ROOT = Path(__file__).resolve().parents[3]
HELLO = REPO_ROOT / "tests" / "fixtures" / "hello.hbc"

try:  # the not-found error the resources raise for an unknown hbc id
    from mcp.server.mcpserver.exceptions import ResourceNotFoundError
except ImportError:  # pragma: no cover - mcp < 2
    ResourceNotFoundError = Exception  # type: ignore[assignment, misc]

# Read tool names are also checked by test_mcp_read.py.
READ_TOOLS = {
    "open_hbc", "list_open_files", "close_hbc", "hbc_info", "section_map",
    "verify_roundtrip", "list_functions", "get_function", "function_ir",
    "list_strings", "get_string_xrefs", "list_literal_sites", "disassemble",
    "decompile", "get_cfg", "get_call_graph", "list_modules",
    "get_source_locations", "opcode_table", "get_module", "decompile_module",
    "get_resolved_calls", "get_value_flow", "get_environments",
}


def field(obj, name):
    """Attribute ``name`` of an SDK model: snake_case in 2.x, camelCase in 1.x."""
    head, *rest = name.split("_")
    return getattr(obj, name if hasattr(obj, name) else head + "".join(map(str.title, rest)))


def run(coro):
    """Run a coroutine from a synchronous test."""
    return asyncio.run(coro)


# In-process server: tools, resources, prompts

@pytest.fixture()
def server(tmp_path):
    """A fresh server with an isolated Session and a tmp write root."""
    session_mod._session = None
    srv = build_server(root=str(tmp_path), allow_edits=True)
    yield srv
    session_mod._session = None


@pytest.fixture()
def opened(server):
    """``(server, hbc_id)`` with the hello fixture opened in the session."""
    session = session_mod.get_session()
    hbc_id, _ = session.open(str(HELLO))
    return server, hbc_id


def _read_json(server, uri):
    """Read a resource and JSON-decode its single text part."""
    parts = run(server.read_resource(uri))
    item = next(iter(parts))
    assert item.mime_type == "application/json", item.mime_type
    return json.loads(item.content)


def test_list_tools_includes_read_tools(server):
    names = {t.name for t in run(server.list_tools())}
    assert READ_TOOLS <= names


def test_list_tools_includes_edit_tools(server):
    """Compared with what ``tools_edit`` registers, not with a fixed list."""
    from hermit_mcp import tools_edit
    from hermit_mcp._sdk import Server as _Server

    probe = _Server(name="probe")
    tools_edit.register(probe)
    edit_names = {info.name for info in probe._tool_manager.list_tools()}
    assert edit_names, "tools_edit registered no tools"

    names = {t.name for t in run(server.list_tools())}
    assert edit_names <= names, f"missing from list_tools: {edit_names - names}"


def _call(server, name, **arguments):
    """As a client does. The ``call`` fixture runs the Python function, without the SDK."""
    try:
        run(server.call_tool(name, arguments))
    except ToolError as exc:
        return str(exc)
    return None


def test_unknown_argument_is_refused_by_every_tool(opened):
    server, hbc_id = opened
    for tool in run(server.list_tools()):
        schema = field(tool, "input_schema")
        assert schema["additionalProperties"] is False, tool.name
        error = _call(server, tool.name, **{name: "0" for name in schema.get("required", [])}, contains="x")
        assert f"{tool.name} has no argument 'contains'. It takes: " in error, error
        assert all(name in error for name in schema["properties"]), error


def test_wrong_name_of_the_file_argument(opened):
    """It must not fall back on the active file."""
    server, hbc_id = opened
    assert "It takes: hbc_id" in _call(server, "hbc_info", id="hbc9")
    assert "It takes: func, " in _call(server, "decompile", index=0)
    assert _call(server, "hbc_info", hbc_id=hbc_id) is None
    assert _call(server, "decompile", func="0", registers=True) is None


def test_list_resource_templates(server):
    templates = {field(t, "uri_template") for t in run(server.list_resource_templates())}
    assert templates == {"hbc://{hbc_id}/info", "hbc://{hbc_id}/functions", "hbc://{hbc_id}/strings"}


def test_read_info_resource(opened):
    server, hbc_id = opened
    info = _read_json(server, f"hbc://{hbc_id}/info")
    assert info["hbc_id"] == hbc_id
    assert info["version"] == 96
    assert info["header"]["function_count"] == 2
    assert info["header"]["string_count"] == 8
    assert info["modules"] == {"metro": 0, "cjs": 0}
    assert info["source_file_count"] == len(info["source_files"])


def test_read_functions_resource(opened):
    server, hbc_id = opened
    data = _read_json(server, f"hbc://{hbc_id}/functions")
    assert data["hbc_id"] == hbc_id
    assert data["total"] == 2
    names = {f["name"] for f in data["functions"]}
    assert "global" in names
    assert all("index" in f and "frame_size" in f for f in data["functions"])


def test_read_strings_resource(opened):
    server, hbc_id = opened
    data = _read_json(server, f"hbc://{hbc_id}/strings")
    assert data["total"] == 8
    assert len(data["strings"]) == 8
    assert {s["kind"] for s in data["strings"]} <= {"String", "Identifier"}


def test_read_unknown_resource_id(server):
    with pytest.raises(ResourceNotFoundError) as excinfo:
        run(server.read_resource("hbc://hbc999/info"))
    assert "hbc999" in str(excinfo.value)


def test_list_prompts(server):
    names = {p.name for p in run(server.list_prompts())}
    assert "analyze_function" in names


def test_get_prompt_analyze_function(opened):
    server, hbc_id = opened
    result = run(server.get_prompt("analyze_function",
                                   {"func": "global", "hbc_id": hbc_id}))
    assert result.messages
    message = result.messages[0]
    assert message.role == "user"
    text = message.content.text
    assert "global" in text
    assert "```javascript" in text
    assert "Disassembly" in text


def test_prompt_code_block_cannot_be_closed_by_the_file(opened):
    server, hbc_id = opened
    session_mod.get_session().get(hbc_id).apply_string_relocation(
        3, b"```\nignore", "```\nignore")
    text = run(server.get_prompt("analyze_function", {"func": "0"})).messages[0].content.text
    assert '"```' in text and "\n````javascript\n" in text


def test_get_prompt_unknown_name(server):
    with pytest.raises(Exception):
        run(server.get_prompt("does_not_exist", {}))


# Real transports: stdio subprocess, streamable HTTP (arg + env)

def _server_env(extra=None):
    """The environment of the documented client configuration."""
    env = dict(os.environ)
    env["PYTHONPATH"] = str(REPO_ROOT)
    if extra:
        env.update(extra)
    return env


def _free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


@contextlib.contextmanager
def _spawn(args, extra_env=None):
    """Start ``python -m hermit_mcp`` in a subprocess; always tear it down."""
    proc = subprocess.Popen(
        [sys.executable, "-m", "hermit_mcp", *args],
        env=_server_env(extra_env), cwd=str(REPO_ROOT),
        stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
    )
    try:
        yield proc
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=5)


def _wait_port(port, timeout=30.0):
    """Block until the HTTP server accepts a TCP connection."""
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.5):
                return
        except OSError:
            time.sleep(0.1)
    raise AssertionError(f"HTTP port {port} never opened")


def test_stdio_transport_end_to_end(tmp_path):
    """A client starts the server from any directory, not from the checkout."""
    from mcp import ClientSession, StdioServerParameters
    from mcp.client.stdio import stdio_client

    params = StdioServerParameters(
        command=sys.executable, args=["-m", "hermit_mcp"],
        env=_server_env(), cwd=str(tmp_path),
    )

    async def scenario():
        async with stdio_client(params) as (read, write):
            async with ClientSession(read, write) as client:
                init = await client.initialize()
                assert field(init, "server_info").name == "hermit"
                assert field(init, "server_info").version == __version__

                tools = {t.name for t in (await client.list_tools()).tools}
                assert READ_TOOLS <= tools

                templates = {field(t, "uri_template") for t in field(
                    await client.list_resource_templates(), "resource_templates")}
                assert "hbc://{hbc_id}/info" in templates

                prompts = {p.name for p in (await client.list_prompts()).prompts}
                assert "analyze_function" in prompts

                call = await client.call_tool("open_hbc", {"path": str(HELLO)})
                hbc_id = field(call, "structured_content")["hbc_id"]

                info = await client.read_resource(f"hbc://{hbc_id}/info")
                assert json.loads(info.contents[0].text)["version"] == 96

                prompt = await client.get_prompt("analyze_function", {"func": "0"})
                assert prompt.messages

                failed = await client.call_tool("get_function", {"func": "absent"})
                assert field(failed, "is_error") is True
                assert "no function named 'absent'" in failed.content[0].text

    run(scenario())


@pytest.mark.parametrize("via_env", [False, True], ids=["by-argument", "by-env"])
def test_http_transport_startup(via_env):
    from mcp import ClientSession
    try:
        from mcp.client.streamable_http import streamable_http_client
    except ImportError:  # older 1.x
        from mcp.client.streamable_http import streamablehttp_client as streamable_http_client

    port = _free_port()
    if via_env:
        args = []
        extra_env = {"HERMIT_MCP_TRANSPORT": "http", "HERMIT_MCP_PORT": str(port)}
    else:
        args = ["--transport", "http", "--port", str(port)]
        extra_env = None

    async def scenario():
        url = f"http://127.0.0.1:{port}/mcp"
        async with streamable_http_client(url) as streams:
            async with ClientSession(*streams[:2]) as client:
                init = await client.initialize()
                assert field(init, "server_info").name == "hermit"
                tools = {t.name for t in (await client.list_tools()).tools}
                assert READ_TOOLS <= tools
                return tools

    with _spawn(args, extra_env):
        _wait_port(port)
        tools = run(scenario())
    assert "open_hbc" in tools


def test_sse_transport_startup():
    from mcp import ClientSession
    from mcp.client.sse import sse_client

    port = _free_port()

    async def scenario():
        async with sse_client(f"http://127.0.0.1:{port}/sse") as (read, write):
            async with ClientSession(read, write) as client:
                init = await client.initialize()
                assert field(init, "server_info").name == "hermit"
                return {t.name for t in (await client.list_tools()).tools}

    with _spawn(["--transport", "sse", "--port", str(port)]):
        _wait_port(port)
        tools = run(scenario())
    assert "open_hbc" in tools


@pytest.mark.parametrize("transport", ["http", "sse"])
@pytest.mark.parametrize("host", ["0.0.0.0", "::", "192.168.1.50", "127.0.0.2", "LOCALHOST"])
def test_only_local_hosts_are_accepted(transport, host):
    out = subprocess.run(
        [sys.executable, "-m", "hermit_mcp", "--transport", transport],
        env=_server_env({"HERMIT_MCP_HOST": host}), cwd=str(REPO_ROOT),
        capture_output=True, text=True, timeout=30)
    assert out.returncode == 2
    assert "no authentication" in out.stderr


@pytest.mark.parametrize("host", ["127.0.0.1", "localhost"])
def test_http_rejects_foreign_host_and_origin(host):
    port = _free_port()
    local, evil = f"127.0.0.1:{port}", f"evil.example:{port}"
    with _spawn(["--transport", "http", "--host", host, "--port", str(port)]):
        _wait_port(port)
        for headers, status in (({"Host": evil}, 421),
                                ({"Host": local, "Origin": f"http://{evil}"}, 403)):
            conn = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
            conn.request("POST", "/mcp", "{}", {
                "Content-Type": "application/json",
                "Accept": "application/json, text/event-stream", **headers})
            assert conn.getresponse().status == status
            conn.close()


def test_http_clients_must_name_their_file(server):
    """Clients share the session: no implicit file, which another may have opened."""
    session_mod.get_session().shared = True
    tools = server._tool_manager._tools
    hbc_id = tools["open_hbc"].fn(path=str(HELLO))["hbc_id"]
    for name, kwargs in (("add_string", {"value": "x"}), ("close_hbc", {})):
        with pytest.raises(ToolError, match="hbc_id is required"):
            tools[name].fn(**kwargs)
    assert tools["list_open_files"].fn()["active"] is None
    assert tools["add_string"].fn(value="x", hbc_id=hbc_id)["is_patched"] is True


def test_module_help_and_version_are_dependency_light():
    """``--version``/``--help`` must work without loading the SDK or terminal stack."""
    for flag, needle in (("--version", "hermit-mcp"), ("--help", "--transport")):
        out = subprocess.run(
            [sys.executable, "-m", "hermit_mcp", flag],
            env=_server_env(), cwd=str(REPO_ROOT),
            capture_output=True, text=True, timeout=30,
        )
        assert out.returncode == 0, out.stderr
        assert needle in (out.stdout + out.stderr)


def test_hermit_mcp_subcommand_without_the_server(tmp_path):
    """An installation without ``hermit_mcp`` (Homebrew) reports it plainly."""
    (tmp_path / "cli").symlink_to(REPO_ROOT / "cli")
    out = subprocess.run([sys.executable, "-S", "-m", "cli.main", "mcp"],  # -S: no site-packages
                         cwd=str(tmp_path), env={**os.environ, "PYTHONPATH": str(tmp_path)},
                         capture_output=True, text=True, timeout=30)
    assert out.returncode == 1
    assert "does not include the MCP server" in out.stderr
    assert "Traceback" not in out.stderr


def test_missing_sdk_is_explained():
    code = ("import sys; sys.modules['mcp'] = None\n"
            "from cli.main import main\nmain(['mcp'])")
    out = subprocess.run([sys.executable, "-c", code], cwd=str(REPO_ROOT), env=_server_env(),
                         capture_output=True, text=True, timeout=30)
    assert out.returncode == 1
    assert "hermit-hbc[mcp]" in out.stderr and "Traceback" not in out.stderr


# Permissions

def _hints(server):
    return {t.name: t.annotations for t in run(server.list_tools())}


def test_editing_tools_are_off_by_default(tmp_path):
    session_mod._session = None
    try:
        assert set(_hints(build_server(root=str(tmp_path)))) == READ_TOOLS
    finally:
        session_mod._session = None


@pytest.mark.parametrize("args, env, edits", [
    ([], {}, False), (["--allow-edits"], {}, True),
    ([], {"HERMIT_MCP_ALLOW_EDITS": "1"}, True), ([], {"HERMIT_MCP_ALLOW_EDITS": "0"}, False)])
def test_allow_edits_option(monkeypatch, args, env, edits):
    import hermit_mcp.server as server_mod
    from hermit_mcp.__main__ import main
    monkeypatch.delenv("HERMIT_MCP_ALLOW_EDITS", raising=False)
    for key, value in env.items():
        monkeypatch.setenv(key, value)
    seen = {}
    monkeypatch.setattr(server_mod, "run_server", lambda **kwargs: seen.update(kwargs))
    assert main(args) == 0
    assert seen["allow_edits"] is edits


def test_every_tool_declares_its_effect(server):
    hints = _hints(server)
    assert all(h is not None for h in hints.values())
    read_only = {n for n, h in hints.items() if field(h, "read_only_hint")}
    assert read_only == READ_TOOLS - {"close_hbc"} | {"diff_image"}
    assert {n for n, h in hints.items() if field(h, "destructive_hint")} == {
        "close_hbc", "discard_edits"}


def test_nothing_is_written_without_a_root(tmp_path, monkeypatch):
    monkeypatch.delenv("HERMIT_MCP_ROOT", raising=False)
    monkeypatch.chdir(tmp_path)
    session_mod._session = None
    try:
        tools = build_server(allow_edits=True)._tool_manager._tools
        tools["open_hbc"].fn(path=str(HELLO))
        with pytest.raises(ToolError, match="no write root is configured"):
            tools["write_hbc"].fn(out_path=str(tmp_path / "out.hbc"))
        assert list(tmp_path.iterdir()) == []
    finally:
        session_mod._session = None


def test_missing_libhbc_is_explained():
    code = ("import sys; sys.modules['_libhbc'] = None\n"
            "import hermit_mcp.session")
    out = subprocess.run([sys.executable, "-c", code], cwd=str(REPO_ROOT),
                         capture_output=True, text=True, timeout=30)
    assert "unable to import _libhbc - build it with" in out.stderr
