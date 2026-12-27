"""`frameSize` is a MINIMUM, not an arbitrary value (fuzzing bug report, 2026-11-14).

`set_function_body`/`add_function` used to trust the caller's `frameSize`
verbatim, checking it only against the 7-bit cap and the exception-handler
growth guard. A body that inserts a `Call*`/`Construct*` needs extra registers
reserved at the TOP of the frame for the callee's call-setup window
(`StackFrameLayout::CallerExtraRegistersAtEnd` + `numArgsIncludingThis`, exactly
how `hermesc` computes a function's `frameSize` - see
`core/src/patcher/module.cpp::computeMinSafeFrameSize`); an undersized
`frameSize` let the VM overlap that window with the caller's own live
registers - undefined reads or SIGSEGV, non-monotonically depending on the
exact value. `set_function_body`/`add_function` now raise `frameSize` to the
safe minimum instead of trusting it, and report the bump via `warnings()`.
"""

import subprocess

import pytest

import _libhbc
from testutil import CORPUS, HERMES, hermes_compiler, run_hermes


def _opcode_table():
    return {d.mnemonic: d.opcode for d in _libhbc.opcode_table(96)}


def _load(name):
    path = CORPUS / name
    if not path.exists():
        pytest.skip(f"missing corpus: {name}")
    return _libhbc.HBCFile.open(str(path))


def _call2_ir(op, target_func_idx, string_idx=0):
    """CreateEnvironment r0; CreateClosure r1,r0,target; LoadConstStringLongIndex
    r2,string_idx; LoadConstUndefined r3; Call2 r4,r1,r3,r2; Ret r3. Max register
    used = r4; one Call2 (1 arg excl. `this`). Exactly the bug report's repro
    shape (Shopify Inbox harness), on a function we control (greeting_g0.hbc)."""
    return [
        (op("CreateEnvironment"), [0], -1, -1, -1),
        (op("CreateClosure"), [1, 0, target_func_idx], -1, -1, -1),
        (op("LoadConstStringLongIndex"), [2, string_idx], -1, -1, -1),
        (op("LoadConstUndefined"), [3], -1, -1, -1),
        (op("Call2"), [4, 1, 3, 2], -1, -1, -1),
        (op("Ret"), [3], -1, -1, -1),
    ]


# The real formula: max register used (r4 -> 5) + CallerExtraRegistersAtEnd (6)
# + numArgsIncludingThis (2 for Call2: `this` + 1 arg) = 13.
_SAFE_MIN = 13


class TestSetFunctionBody:

    @pytest.mark.parametrize("requested", [1, 5, 6, 7, 8, 9, 10, 12])
    def test_undersized_frame_size_is_bumped_and_warned(self, requested):
        f = _load("greeting_g0.hbc")
        m = _libhbc.Module.from_hbcfile(f)
        op = _opcode_table().__getitem__
        m.set_function_body(0, _call2_ir(op, target_func_idx=1), requested)
        m.serialize()
        assert m.warnings() == [
            f"function 0: frameSize raised from {requested} to {_SAFE_MIN} - the "
            "requested value did not cover the registers/call-argument window "
            "used by the new body"
        ]

    @pytest.mark.parametrize("requested", [_SAFE_MIN, 19, 127])
    def test_already_sufficient_frame_size_is_unchanged(self, requested):
        f = _load("greeting_g0.hbc")
        m = _libhbc.Module.from_hbcfile(f)
        op = _opcode_table().__getitem__
        m.set_function_body(0, _call2_ir(op, target_func_idx=1), requested)
        m.serialize()
        assert m.warnings() == []

    def test_bump_past_127_still_rejected(self):
        """The safe minimum can itself exceed the 7-bit cap - the cap check
        applies to the bumped value, not the (possibly tiny) requested one."""
        f = _load("greeting_g0.hbc")
        m = _libhbc.Module.from_hbcfile(f)
        op = _opcode_table().__getitem__
        ir = _call2_ir(op, target_func_idx=1)
        # Force the max register above 127 - overhead so the safe minimum itself
        # overflows the 7-bit field, even though `requested` is tiny.
        ir.append((op("Mov"), [120, 0], -1, -1, -1))
        with pytest.raises(RuntimeError, match="127"):
            m.set_function_body(0, ir, 1)


@pytest.mark.skipif(HERMES is None, reason="hermes not available")
class TestHermesOracle:
    """The exact repro from the bug report: Call2, max register r4, frame_size
    below the real minimum used to produce `undefined is not a function`
    (register corruption) or SIGSEGV, depending on the exact value. After the
    fix every one of these frame_size values round-trips through `hermes`
    without error, because the Module auto-bumps to the safe minimum."""

    @pytest.mark.parametrize("requested", [1, 5, 6, 7, 8, 9, 10, 19, 127])
    def test_patched_module_runs_clean_on_real_vm(self, tmp_path, requested):
        f = _load("greeting_g0.hbc")
        m = _libhbc.Module.from_hbcfile(f)
        op = _opcode_table().__getitem__
        m.set_function_body(0, _call2_ir(op, target_func_idx=1), requested)
        data = m.serialize()

        out = tmp_path / f"frametest_{requested}.hbc"
        out.write_bytes(bytes(data))
        r = run_hermes(out)
        assert r.returncode == 0, (requested, r.stdout, r.stderr)
        assert "TypeError" not in r.stderr
        assert "is not a function" not in r.stderr


class TestAddFunction:

    def test_undersized_frame_size_is_bumped_and_warned(self):
        f = _load("greeting_g0.hbc")
        m = _libhbc.Module.from_hbcfile(f)
        op = _opcode_table().__getitem__
        m.add_function(_call2_ir(op, target_func_idx=1), 1)
        m.serialize()
        assert m.warnings() == [
            f"add_function: frameSize raised from 1 to {_SAFE_MIN} - the "
            "requested value did not cover the registers/call-argument window "
            "used by the new body"
        ]

    def test_already_sufficient_frame_size_is_unchanged(self):
        f = _load("greeting_g0.hbc")
        m = _libhbc.Module.from_hbcfile(f)
        op = _opcode_table().__getitem__
        m.add_function(_call2_ir(op, target_func_idx=1), _SAFE_MIN)
        m.serialize()
        assert m.warnings() == []

    def test_no_registers_no_calls_keeps_requested_value(self):
        """Regression guard: a body with no registers/calls must not have its
        frameSize forced to a nonzero floor (computeMinSafeFrameSize returns 0,
        never lowering an otherwise-valid value)."""
        f = _load("greeting_g0.hbc")
        m = _libhbc.Module.from_hbcfile(f)
        op = _opcode_table().__getitem__
        ir = [(op("LoadConstUndefined"), [0], -1, -1, -1), (op("Ret"), [0], -1, -1, -1)]
        idx = m.add_function(ir, 1)
        m.serialize()
        assert m.warnings() == []
        assert idx == f.header().function_count


# CallerExtraRegistersAtEnd: one more slot (SHLocals) from v98 on.
@pytest.mark.parametrize("version, extra", [(94, 6), (95, 6), (96, 6), (98, 7), (99, 7)])
class TestEveryVersion:

    @staticmethod
    def _compile(version, source, tmp_path):
        hermes = hermes_compiler(version)
        if hermes is None:
            pytest.skip(f"no hermes for HBC {version}")
        js, hbc = tmp_path / "a.js", tmp_path / "a.hbc"
        js.write_text(source)
        subprocess.run([hermes, "-O", "-emit-binary", "-out", str(hbc), str(js)], check=True)
        return hermes, _libhbc.HBCFile.open(str(hbc))

    def test_window_of_an_added_call(self, version, extra, tmp_path):
        _, f = self._compile(version, "print(1);", tmp_path)
        op = {d.mnemonic: d.opcode for d in _libhbc.opcode_table(version)}
        m = _libhbc.Module.from_hbcfile(f)
        idx = m.add_function([(op["LoadConstUndefined"], [0], -1, -1, -1),
                              (op["Call1"], [0, 0, 0], -1, -1, -1),
                              (op["Ret"], [0], -1, -1, -1)], 1)
        out = tmp_path / "patched.hbc"
        out.write_bytes(bytes(m.serialize()))
        assert _libhbc.HBCFile.open(str(out)).functions()[idx].frameSize == 1 + extra + 1

    def test_window_agrees_with_the_compiler(self, version, extra, tmp_path):
        """A function whose only call is a Call1 needs no more than hermesc gives it."""
        _, f = self._compile(version, "globalThis.t = function (f) { 'use strict'; return f(); };", tmp_path)
        t = next(x for x in f.functions() if any(i.mnemonic == "Call1" for i in f.disasm(x.index)))
        used = 1 + max(o.u32 for i in f.disasm(t.index) for o in i.operands
                       if o.type in (_libhbc.OperandType.Reg8, _libhbc.OperandType.Reg32))
        assert t.frameSize == used + extra + 1

    def test_inserted_call_runs(self, version, extra, tmp_path):
        """The call goes into a function that had none, and its registers survive it."""
        hermes, f = self._compile(
            version, "globalThis.t = function (f, a) { 'use strict'; return a; };"
                     "print(t(function () { print('called'); }, 'kept'));", tmp_path)
        op = {d.mnemonic: d.opcode for d in _libhbc.opcode_table(version)}
        t = next(x for x in f.functions() if x.paramCount == 3)
        m = _libhbc.Module.from_hbcfile(f)
        m.set_function_body(t.index, [(op["LoadParam"], [0, 2], -1, -1, -1),
                                      (op["LoadParam"], [1, 1], -1, -1, -1),
                                      (op["LoadConstUndefined"], [2], -1, -1, -1),
                                      (op["Call1"], [1, 1, 2], -1, -1, -1),
                                      (op["Ret"], [0], -1, -1, -1)], t.frameSize)
        out = tmp_path / "patched.hbc"
        out.write_bytes(bytes(m.serialize()))
        r = subprocess.run([hermes, str(out)], capture_output=True, text=True, timeout=30)
        assert (r.returncode, r.stdout) == (0, "called\nkept\n"), r.stderr


# What the call prints when its arguments are where it looks for them.
FRAME_TOP_CALLS = {
    "Call": ("globalThis.t = function (f) { 'use strict'; return f(1, 2, 3, 4, 5, 6); };"
             "print(t(function (a, b, c, d, e, g) { return [a, b, c, d, e, g].join(); }));",
             "1,2,3,4,5,6\n"),
    "Construct": ("globalThis.t = function (F) { 'use strict'; return new F('x', 'y'); };"
                  "print(t(function (a, b) { this.v = a + b; }).v);",
                  "xy\n"),
    "CallBuiltin": ("globalThis.t = function (a) { 'use strict'; return [0, ...a]; };"
                    "print(t([1, 2]).join());",
                    "0,1,2\n"),
}


@pytest.mark.parametrize("version", [94, 95, 96, 98, 99])
@pytest.mark.parametrize("mnemonic", FRAME_TOP_CALLS)
class TestCallsThatReadTheFrameTop:
    """These calls find their arguments counting from frameSize: with a larger one
    they read other registers, and the function gives wrong results without an error."""

    @staticmethod
    def _function(version, mnemonic, tmp_path):
        source, expected = FRAME_TOP_CALLS[mnemonic]
        hermes, f = TestEveryVersion._compile(version, source, tmp_path)
        t = next(x for x in f.functions() if x.index
                 and any(i.mnemonic == mnemonic for i in f.disasm(x.index)))
        body = [(i.opcode, [float(o.f64 if o.type == _libhbc.OperandType.Double else o.u32)
                            for o in i.operands], -1, -1, i.offset) for i in f.disasm(t.index)]
        op = {d.mnemonic: d.opcode for d in _libhbc.opcode_table(version)}
        return hermes, f, t, body, op, expected

    def test_larger_frame_is_refused(self, version, mnemonic, tmp_path):
        _, f, t, body, op, _ = self._function(version, mnemonic, tmp_path)
        m = _libhbc.Module.from_hbcfile(f)
        # Asked for, needed by a new register, needed by an inserted call.
        new_register = (op["LoadConstUndefined"], [float(t.frameSize)], -1, -1, -1)
        new_call = (op["Call1"], [float(t.frameSize - 1)] * 3, -1, -1, -1)
        for ir, size in ((body, t.frameSize + 1), ([new_register] + body, t.frameSize),
                         ([new_call] + body, t.frameSize)):
            with pytest.raises(RuntimeError, match="arguments from the top of the frame"):
                m.set_function_body(t.index, ir, size)

    def test_same_frame_still_runs(self, version, mnemonic, tmp_path):
        hermes, f, t, body, op, expected = self._function(version, mnemonic, tmp_path)
        m = _libhbc.Module.from_hbcfile(f)
        inserted = (op["LoadConstUndefined"], [0.0], -1, -1, -1)
        m.set_function_body(t.index, [inserted] + body, t.frameSize)
        out = tmp_path / "patched.hbc"
        out.write_bytes(bytes(m.serialize()))
        r = subprocess.run([hermes, str(out)], capture_output=True, text=True, timeout=30)
        assert (r.returncode, r.stdout) == (0, expected), r.stderr
