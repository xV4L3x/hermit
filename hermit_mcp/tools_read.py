"""Read-only MCP tools for HBC inspection.

A failed call raises ``ToolError``, which the SDK reports with ``isError``. No postponed annotations here:
the SDK builds the argument schemas from the runtime ones.
"""

import functools
import json
import os
from typing import Any, Optional

import _libhbc
from cli import modules_view
from cli.display import SlotNamer, closure_children
from hermit_mcp import serde
from hermit_mcp._sdk import ToolError, annotations
from hermit_mcp.session import get_session


# Characters of JSON in one response. More does not fit in a model's context, and a
# single function of a real bundle can take tens of MB.
MAX_RESPONSE = 200_000


# Argument resolution (mirrors cli/repl._resolve_*_arg)

def _strip_prefix(spec: str, prefix: str) -> str:
    return spec[len(prefix):] if spec.startswith(prefix) else spec


def _as_index(spec: Any) -> Optional[int]:
    """Return an index if ``spec`` is an int or a decimal/0x string, else None."""
    if isinstance(spec, bool):
        return None
    if isinstance(spec, int):
        return spec
    s = str(spec).strip()
    try:
        return int(s, 0)
    except ValueError:
        return None


def resolve_func(project, spec: Any):
    """``func`` argument -> ``FunctionInfo``. Accepts an index or a name."""
    funcs = project.hbc.functions()
    if isinstance(spec, int) or (isinstance(spec, str) and _strip_prefix(spec, "func:").isdigit()):
        idx = _as_index(_strip_prefix(str(spec), "func:"))
        if idx is None or not (0 <= idx < len(funcs)):
            raise ValueError(f"function index {spec!r} out of range (0-{len(funcs) - 1})")
        return funcs[idx]

    name = _strip_prefix(str(spec), "func:")
    matches = [f for f in funcs if f.name == name]
    if not matches:
        raise ValueError(f"no function named {name!r}")
    if len(matches) > 1:
        raise ValueError(f"{len(matches)} functions named {name!r} - use an index "
                         f"(indices: {[m.index for m in matches[:20]]})")
    return matches[0]


def resolve_string(project, spec: Any) -> int:
    """``string`` argument -> string index. Accepts an index or an exact value."""
    strings = project.hbc.strings()
    raw = str(spec)
    idx = _as_index(_strip_prefix(raw, "string:"))
    if idx is not None:
        if not (0 <= idx < len(strings)):
            raise ValueError(f"string index {idx} out of range (0-{len(strings) - 1})")
        return idx

    value = _strip_prefix(raw, "string:")
    matches = [i for i, s in enumerate(strings) if s == value]
    if not matches:
        raise ValueError(f"no string equal to {value!r}")
    if len(matches) > 1:
        raise ValueError(f"{len(matches)} strings equal {value!r} - use an index "
                         f"(indices: {matches[:20]})")
    return matches[0]


def resolve_array(project, spec: Any) -> int:
    """``array`` argument -> literal-site index. Numeric only."""
    sites = project.hbc.literal_sites()
    idx = _as_index(_strip_prefix(str(spec), "array:"))
    if idx is None or not (0 <= idx < len(sites)):
        raise ValueError(f"literal site index {spec!r} out of range (0-{len(sites) - 1})")
    return idx


def resolve_module(project, spec: Any):
    """``module`` argument -> ``MetroModule``. Numeric module id only."""
    idx = _as_index(_strip_prefix(str(spec), "module:"))
    mod = next((m for m in project.hbc.recover_modules() if m.module_id == idx), None)
    if mod is None:
        raise ValueError(f"no Metro module {spec!r} in this file")
    return mod


def module_ids(hbc) -> list:
    """Metro module id of every function (None outside a module). A malformed file
    whose modules cannot be analysed only loses the annotation."""
    try:
        return hbc.function_modules()
    except Exception:  # noqa: BLE001
        return [None] * len(hbc.functions())


def _module_functions(project, mod) -> list[int]:
    return [i for i, m in enumerate(project.hbc.function_modules()) if m == mod.module_id]


def _environment_slots(hbc, func_index: int) -> dict:
    """``(function, offset)`` of each environment ``func_index`` creates -> slots
    used. Only that function and the ones nested in it can reach them."""
    children = closure_children(hbc.call_graph())
    nested, stack = {func_index}, [func_index]
    while stack:
        for child in children.get(stack.pop(), ()):
            if child not in nested:
                nested.add(child)
                stack.append(child)
    used: dict = {}
    for i in nested:
        for a in hbc.env_accesses(i):
            if a.resolved and a.env.function == func_index:
                used.setdefault((a.env.function, a.env.offset), set()).add(a.slot)
    return used


# Registration

def check_size(result: Any) -> None:
    size = len(json.dumps(result, ensure_ascii=False))
    if size > MAX_RESPONSE:
        raise ValueError(f"the response has {size:,} characters, over the {MAX_RESPONSE:,} limit: "
                         "use limit/offset or a narrower request")


def _guard(fn, *, check: bool = True):
    """Run a tool under the session lock; any exception becomes a ``ToolError``.
    ``check`` refuses an oversized response."""
    lock = get_session().lock

    @functools.wraps(fn)
    def wrapper(*args, **kwargs):
        try:
            with lock:
                result = fn(*args, **kwargs)
                if check:
                    check_size(result)
                return result
        except Exception as exc:  # noqa: BLE001 - surfaced to the client
            raise ToolError(f"{type(exc).__name__}: {exc}") from exc
    return wrapper


def register(server) -> None:
    """Declare the read-only tools on ``server``."""
    session = get_session()

    def tool(fn):
        return server.tool(description=fn.__doc__,
                           annotations=annotations(read_only=True))(_guard(fn))

    # session management

    @tool
    def open_hbc(path: str, permissive: bool = False) -> dict[str, Any]:
        """Open a Hermes bytecode file, whatever its extension (main.jsbundle,
        index.android.bundle, app.hbc). Returns its ``hbc_id`` ("hbc1", ...), which the
        other tools take, and a header summary. Files are keyed by absolute path,
        so reopening the same file re-selects it and keeps its edits. Open only
        files you trust: a crafted one can crash the server or exhaust memory.
        ``permissive`` opens a file whose string table is malformed, for analysis
        only: every edit on it is refused."""
        hbc_id, project = session.open(path, permissive)
        h = project.hbc.header()
        return {
            "hbc_id": hbc_id,
            "path": project.hbc_path,
            "name": os.path.splitext(os.path.basename(project.hbc_path))[0],
            "version": project.hbc.version(),
            "function_count": h.function_count,
            "string_count": h.string_count,
            "identifier_count": h.identifier_count,
            "is_patched": project.is_patched,
            "is_permissive": project.is_permissive,
        }

    @tool
    def list_open_files() -> dict[str, Any]:
        """List the open HBC files with their hbc_id, path and a short summary."""
        return {"files": session.list(), "active": session.active_id}

    @server.tool(annotations=annotations(read_only=False, destructive=True))
    @_guard
    def close_hbc(hbc_id: Optional[str] = None) -> dict[str, Any]:
        """Close an open HBC file (the active one by default). Unsaved in-memory
        edits are discarded."""
        closed = session.close(hbc_id)
        return {"closed": closed, "active": session.active_id}

    # whole-file views

    @tool
    def hbc_info(hbc_id: Optional[str] = None) -> dict[str, Any]:
        """Summary of a file: header, number of Metro/CJS modules (list_modules
        lists them), number of source files and the first ones, debug info."""
        project = session.get(hbc_id)
        return {"hbc_id": session.id_of(hbc_id), "path": project.hbc_path,
                **serde.file_summary(project.hbc), "is_patched": project.is_patched}

    @tool
    def section_map(hbc_id: Optional[str] = None) -> dict[str, Any]:
        """Every section with its absolute offset, size and alignment."""
        project = session.get(hbc_id)
        return {"sections": [serde.section_to_dict(s) for s in project.hbc.section_map()]}

    @tool
    def verify_roundtrip(hbc_id: Optional[str] = None) -> dict[str, Any]:
        """Rebuild the current image through the structural serializer and compare
        it with the in-memory bytes; reports the SHA-1 of both."""
        import hashlib

        project = session.get(hbc_id)
        image = project.image_bytes
        out = bytes(_libhbc.Module.from_hbcfile(project.hbc).serialize())
        return {
            "byte_identical": out == image,
            "is_patched": project.is_patched,
            "image_size": len(image),
            "serialized_size": len(out),
            "image_sha1": hashlib.sha1(image).hexdigest(),
            "serialized_sha1": hashlib.sha1(out).hexdigest(),
        }

    # functions

    @tool
    def list_functions(hbc_id: Optional[str] = None, filter: Optional[str] = None,
                       limit: int = 100, offset: int = 0,
                       module: Any = None) -> dict[str, Any]:
        """Functions with parameters, registers and flags, paginated with
        ``limit``/``offset`` (big bundles have tens of thousands). ``filter`` is
        a case-insensitive substring of the name; ``module`` keeps the functions
        of one Metro module. ``module_id`` is set on every function of a module."""
        project = session.get(hbc_id)
        f = project.hbc
        funcs = list(f.functions())
        owners = module_ids(f)

        if module is not None:
            wanted = resolve_module(project, module).module_id
            funcs = [x for x in funcs if owners[x.index] == wanted]
        if filter:
            needle = filter.lower()
            funcs = [x for x in funcs if needle in x.name.lower()]

        page, total = serde.paginate(funcs, limit, offset)
        return {
            "total": total,
            "offset": max(0, offset or 0),
            "limit": limit,
            "functions": [serde.func_to_dict(x, module_id=owners[x.index])
                          for x in page],
        }

    @tool
    def get_function(func: Any, hbc_id: Optional[str] = None) -> dict[str, Any]:
        """Full metadata of one function (index or name), exception handlers included."""
        project = session.get(hbc_id)
        return {"function": serde.func_to_dict(resolve_func(project, func))}

    @tool
    def function_ir(func: Any, hbc_id: Optional[str] = None,
            limit: int = 500, offset: int = 0) -> dict[str, Any]:
        """Current body of a function as an IR list, to edit and pass to
        assemble_function.

        Pass the entries back as they are, or as ``[opcode, operand_values,
        jump_target, addr_operand_pos, orig_offset]``. Edit ``operand_values``:
        ``operands`` is informative and ignored by assemble_function.
        ``jump_target`` is the index (in the whole list) of the target instruction,
        or null for a non-branch. ``limit``/``offset`` count instructions:
        assemble_function needs all of them."""
        project = session.get(hbc_id)
        f = resolve_func(project, func)
        instrs = project.hbc.disasm(f.index)

        # Branch targets refer to instruction indices, not byte offsets.
        offset_to_idx = {ins.offset: i for i, ins in enumerate(instrs)}
        out = []
        for i, ins in enumerate(instrs):
            addr_pos = -1
            jump_target = None
            for pos, op in enumerate(ins.operands):
                tname = getattr(op.type, "name", str(op.type))
                if tname in ("Addr8", "Addr32"):
                    addr_pos = pos
                    tgt = ins.offset + op.i32
                    jump_target = offset_to_idx.get(tgt)
                    break
            out.append({
                "index": i,
                "opcode": ins.opcode,
                "mnemonic": ins.mnemonic,
                "operands": [serde.operand_to_dict(o) for o in ins.operands],
                "operand_values": [
                    (o.f64 if getattr(o.type, "name", "") == "Double" else o.u32)
                    for o in ins.operands
                ],
                "jump_target": jump_target,
                "addr_operand_pos": addr_pos,
                "orig_offset": ins.offset,
            })
        return {"function_index": f.index, "name": f.name, "frame_size": f.frameSize,
                "shared": f.shared, "overflowed": f.overflowed,
                **serde.page("instructions", out, limit, offset)}

    # strings

    @tool
    def list_strings(hbc_id: Optional[str] = None, kind: Optional[str] = None,
                     filter: Optional[str] = None, limit: int = 100,
                     offset: int = 0) -> dict[str, Any]:
        """String table entries (value, kind, encoding), paginated. ``kind`` is
        "string" or "identifier"; ``filter`` is
        a case-insensitive substring of the value. Property names are here too, as
        identifiers."""
        project = session.get(hbc_id)
        f = project.hbc
        strings = list(f.strings())
        kinds = list(f.string_kinds())
        entries = list(f.string_entries())

        want = None
        if kind:
            k = kind.lower().rstrip("s")
            if k not in ("string", "identifier"):
                raise ValueError('kind must be "string" or "identifier"')
            want = k

        needle = filter.lower() if filter else None
        rows = []
        for i, value in enumerate(strings):
            kname = getattr(kinds[i], "name", str(kinds[i])).lower()
            if want and kname != want:
                continue
            if needle and needle not in value.lower():
                continue
            e = entries[i]
            rows.append({
                "index": i,
                "value": value,
                "kind": getattr(kinds[i], "name", str(kinds[i])),
                **serde.string_entry_to_dict(e),
            })

        return serde.page("strings", rows, limit, offset)

    @tool
    def get_string_xrefs(string: Any, hbc_id: Optional[str] = None,
            limit: int = 500, offset: int = 0) -> dict[str, Any]:
        """Every instruction that references a string (index or exact value),
        array and object literal elements included (``kind`` of each site).
        Also finds where a property or global is read or written, by name:
        ``string="getHost"`` gives the GetById and PutById of ``x.getHost``. For a
        part of a name, search it with list_strings first."""
        project = session.get(hbc_id)
        idx = resolve_string(project, string)
        xref = project.hbc.string_xrefs(string_index=idx)
        sites = [serde.xref_site_to_dict(s) for s in xref.sites] if xref is not None else []
        return {"string_index": idx, "string_value": project.hbc.strings()[idx],
                **serde.page("sites", sites, limit, offset)}

    # literals

    @tool
    def list_literal_sites(hbc_id: Optional[str] = None, func: Any = None,
                           kind: Optional[str] = None, filter: Optional[str] = None,
                           decode: bool = True, limit: int = 100,
                           offset: int = 0) -> dict[str, Any]:
        """Array and object literal sites (NewArrayWithBuffer/NewObjectWithBuffer),
        decoded from the SLP buffers. ``kind`` is "array" or "object"; ``func``
        restricts to one function; ``filter`` is a case-insensitive substring of
        the elements. ``index`` is the ``site`` argument of the literal edit tools."""
        project = session.get(hbc_id)
        f = project.hbc
        sites = list(f.literal_sites())

        func_filter = None
        if func is not None:
            func_filter = resolve_func(project, func).index

        kind_filter = None
        if kind:
            k = kind.lower().rstrip("s")
            if k not in ("array", "object"):
                raise ValueError('kind must be "array" or "object"')
            kind_filter = (k == "object")

        literals = serde.LiteralDecoder(f)
        needle = filter.lower() if filter else None
        rows = []
        for index, site in enumerate(sites):
            if func_filter is not None and site.function_index != func_filter:
                continue
            if kind_filter is not None and site.is_object != kind_filter:
                continue
            d = {"index": index, **serde.literal_site_to_dict(site, literals, decode=decode)}
            if needle:
                text = " ".join(str(e.get("string", e.get("value"))) for e in d.get("elements", []))
                if needle not in text.lower():
                    continue
            rows.append(d)

        return serde.page("sites", rows, limit, offset)

    # disassembly / decompilation / CFG

    @tool
    def disassemble(func: Any, hbc_id: Optional[str] = None,
            limit: int = 500, offset: int = 0) -> dict[str, Any]:
        """Disassembly of a function (index or name), paginated by instruction."""
        project = session.get(hbc_id)
        f = resolve_func(project, func)
        instrs = project.hbc.disasm(f.index)
        return {
            "function": serde.func_to_dict(f),
            **serde.page("instructions", (serde.instruction_to_dict(i) for i in instrs),
                         limit, offset),
        }

    @tool
    def decompile(func: Any, nested: bool = False, registers: bool = False, limit: int = 1500,
                  offset: int = 0, hbc_id: Optional[str] = None) -> dict[str, Any]:
        """Decompiled JavaScript of one function (deterministic, no AI).
        ``nested=true`` writes the inner functions in place and declares every
        variable: JavaScript that can be run. ``registers=true`` writes one line per
        instruction, by register: the view to read before patching.
        ``limit``/``offset`` count lines."""
        project = session.get(hbc_id)
        f = resolve_func(project, func)
        lines = project.hbc.decompile(f.index, nested=nested, clean=not registers).split("\n")
        rows, total = serde.paginate(lines, limit, offset)
        return {"function_index": f.index, "name": f.name, "total_lines": total,
                "offset": max(0, offset or 0), "limit": limit, "javascript": "\n".join(rows)}

    @tool
    def get_cfg(func: Any, dot: bool = False, with_instructions: bool = False,
                hbc_id: Optional[str] = None,
            limit: int = 200, offset: int = 0) -> dict[str, Any]:
        """Control-flow graph of a function: basic blocks and edges. ``dot=true``
        also returns the graph in Graphviz DOT format. ``limit``/``offset`` count
        blocks."""
        project = session.get(hbc_id)
        f = resolve_func(project, func)
        cfg = project.hbc.cfg(f.index)
        out = serde.cfg_to_dict(cfg, with_instructions=with_instructions)
        out.update(serde.page("blocks", out["blocks"], limit, offset))
        out["function_index"] = f.index
        out["name"] = f.name
        if dot:
            from cli.cfg_dot import cfg_to_dot
            out["dot"] = cfg_to_dot(cfg, f)
        return out

    @tool
    def get_call_graph(func: Any = None, direction: Optional[str] = None,
                       hbc_id: Optional[str] = None,
            limit: int = 500, offset: int = 0) -> dict[str, Any]:
        """Call graph. With ``func``, returns the edges around it (``direction``:
        "callers", "callees" or "both"); without it, a summary of the whole graph."""
        project = session.get(hbc_id)
        edges = list(project.hbc.call_graph())
        if func is None:
            return {
                "total": len(edges),
                "resolved": sum(1 for e in edges if e.is_resolved),
                "unresolved": sum(1 for e in edges if not e.is_resolved),
            }

        f = resolve_func(project, func)
        direction = (direction or "both").lower()
        if direction not in ("callers", "callees", "both"):
            raise ValueError('direction must be "callers", "callees" or "both"')
        selected = []
        for e in edges:
            is_caller = e.callee_index == f.index
            is_callee = e.caller_index == f.index
            if (direction in ("callers", "both") and is_caller) or \
               (direction in ("callees", "both") and is_callee):
                selected.append(serde.call_site_to_dict(e))
        return {"function_index": f.index, "name": f.name,
                "direction": direction, **serde.page("edges", selected, limit, offset)}

    # value analysis

    @tool
    def get_resolved_calls(func: Any, direction: str = "callees",
                           hbc_id: Optional[str] = None,
            limit: int = 500, offset: int = 0) -> dict[str, Any]:
        """Calls whose target the value analysis proves: through registers,
        closure variables and module exports, across modules. Completes
        get_call_graph, which only sees direct calls and closure creations.
        ``direction``: "callees" (calls made by the function) or "callers". The
        first "callers" request indexes the whole file, which can take tens of
        seconds on a large bundle."""
        project = session.get(hbc_id)
        f = resolve_func(project, func)
        direction = direction.lower()
        if direction == "callees":
            calls = [serde.resolved_call_to_dict(c) for c in project.hbc.resolved_calls(f.index)]
        elif direction == "callers":
            calls = [serde.caller_site_to_dict(c) for c in project.hbc.function_callers(f.index)]
        else:
            raise ValueError('direction must be "callers" or "callees"')
        return {"function_index": f.index, "name": f.name,
                "direction": direction, **serde.page("calls", calls, limit, offset)}

    @tool
    def get_value_flow(func: Any, hbc_id: Optional[str] = None,
            limit: int = 500, offset: int = 0) -> dict[str, Any]:
        """Values the analysis proves for the operands and the result of each
        instruction (globals, modules, closures, constants). ``null`` means not
        known; instructions with nothing known are omitted."""
        project = session.get(hbc_id)
        f = resolve_func(project, func)
        mnemonics = {i.offset: i.mnemonic for i in project.hbc.disasm(f.index)}
        known = [iv for iv in project.hbc.value_flow(f.index)
                 if iv.result is not None or any(v is not None for v in iv.operands)]
        out = serde.page("instructions", known, limit, offset)
        out["instructions"] = [serde.instr_values_to_dict(project.hbc, iv, mnemonics[iv.offset])
                               for iv in out["instructions"]]
        return {"function_index": f.index, "name": f.name, **out}

    @tool
    def get_environments(func: Any, hbc_id: Optional[str] = None) -> dict[str, Any]:
        """Closure environments of a function: the ones it creates, with each
        slot's variable name (debug info), proven value and loads/stores; the one
        it captures; and its own accesses (``env`` is null when not traced)."""
        project = session.get(hbc_id)
        f = resolve_func(project, func)
        hbc = project.hbc
        namer = SlotNamer(hbc, hbc.functions())
        created = hbc.environments(f.index)
        slots = _environment_slots(hbc, f.index) if created else {}
        return {
            "function_index": f.index,
            "name": f.name,
            "environments": [{
                "offset": e.env.offset,
                "is_inner": e.is_inner,
                "parent_known": e.parent_known,
                "parent": serde.env_key_to_dict(e.parent) if e.has_parent else None,
                "slots": [{
                    "slot": slot,
                    "name": namer.name(e.env, slot) or None,
                    "value": serde.value_to_dict(hbc, hbc.env_slot_value(e.env, slot)),
                    "uses": [serde.env_slot_use_to_dict(u)
                             for u in hbc.env_slot_uses(e.env, slot)],
                } for slot in sorted(slots.get((e.env.function, e.env.offset), ()))],
            } for e in created],
            "captured": serde.env_key_to_dict(hbc.captured_environment(f.index)),
            "accesses": [serde.env_access_to_dict(a) for a in hbc.env_accesses(f.index)],
        }

    # modules, sources, opcodes

    @tool
    def list_modules(hbc_id: Optional[str] = None, limit: int = 500,
                     offset: int = 0) -> dict[str, Any]:
        """Metro modules (``__d`` pattern) and native CJS modules. ``limit`` and
        ``offset`` apply to each of the two lists."""
        f = session.get(hbc_id).hbc
        out: dict[str, Any] = {}
        for kind, read, to_dict in (("metro", f.recover_modules, serde.module_to_dict),
                                    ("cjs", f.cjs_modules, serde.cjs_module_to_dict)):
            try:
                rows, total = serde.paginate(read(), limit, offset)
                out[kind], out[f"{kind}_total"] = [to_dict(m) for m in rows], total
            except Exception as exc:  # noqa: BLE001 - one broken table must not hide the other
                out[kind], out[f"{kind}_error"] = [], str(exc)
        return out

    @tool
    def get_module(module: Any, hbc_id: Optional[str] = None) -> dict[str, Any]:
        """One Metro module (by id): factory, functions, dependencies, exports and
        the modules that include it. A ``null`` dependency is an optional one that
        Metro left unresolved."""
        project = session.get(hbc_id)
        f = project.hbc
        mod = resolve_module(project, module)
        return {
            **serde.module_to_dict(mod),
            "is_entry": mod.module_id in f.metro_entry_modules(),
            "define_offset": mod.define_offset,
            "functions": _module_functions(project, mod),
            "dependencies_known": mod.dependencies_known,
            "dependencies": list(mod.dependencies),
            "included_by": [{"module_id": m.module_id, "dependency_indices": idx}
                            for m, idx in modules_view.module_callers(mod, f.recover_modules())],
            "exports": serde.module_exports_to_dict(f, f.module_exports(mod.module_id)),
        }

    @tool
    def decompile_module(module: Any, nested: bool = False, registers: bool = False,
                         limit: int = 50, offset: int = 0, hbc_id: Optional[str] = None) -> dict[str, Any]:
        """Decompiled JavaScript of the functions of a Metro module (by id), in
        index order, paginated with ``limit``/``offset``. ``nested=true`` returns
        its factory only, with every inner function written in place.
        ``registers=true`` writes one line per instruction, by register."""
        project = session.get(hbc_id)
        mod = resolve_module(project, module)
        indices = [mod.function_index] if nested else _module_functions(project, mod)
        page, total = serde.paginate(indices, limit, offset)
        funcs = project.hbc.functions()
        return {
            "module_id": mod.module_id,
            "total": total,
            "offset": max(0, offset or 0),
            "limit": limit,
            "functions": [{"function_index": i, "name": funcs[i].name,
                           "javascript": project.hbc.decompile(i, nested=nested, clean=not registers)}
                          for i in page],
        }

    @tool
    def get_source_locations(func: Any, hbc_id: Optional[str] = None,
            limit: int = 500, offset: int = 0) -> dict[str, Any]:
        """Debug source locations (address -> line/column) of a function."""
        project = session.get(hbc_id)
        f = resolve_func(project, func)
        locs = [serde.source_location_to_dict(l)
                for l in project.hbc.source_locations(f.index)]
        return {"function_index": f.index, **serde.page("locations", locs, limit, offset)}

    @tool
    def opcode_table(version: Optional[int] = None, hbc_id: Optional[str] = None) -> dict[str, Any]:
        """Opcode table of an HBC version (default: the active
        project's version, else 96)."""
        if version is None:
            project = session.get(hbc_id) if hbc_id is not None else session.active
            version = project.hbc.version() if project is not None else 96
        table = _libhbc.opcode_table(version)
        if not table:
            raise ValueError(f"unsupported HBC version: {version}")
        return {"version": version,
                "opcodes": [serde.opcode_desc_to_dict(d) for d in table]}
