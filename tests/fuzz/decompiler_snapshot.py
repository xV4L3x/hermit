#!/usr/bin/env python3
"""Checks that a change leaves the output of the decompiler as it was, byte for byte.

    .venv/bin/python tests/fuzz/decompiler_snapshot.py save before.json DIR_OR_HBC...
    (change the decompiler, rebuild)
    .venv/bin/python tests/fuzz/decompiler_snapshot.py check before.json

Hashes what every function gives, on its own and nested. In files with more than
2000 functions the nested form is taken of one function in 20: it contains the
functions inside it. Exit status of `check`: 0 if nothing changed, 1 otherwise.
"""

import argparse
import hashlib
import json
import os
import resource
import sys
import time
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

try:
    import _libhbc
except ImportError:
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "build" / "bindings"))
    import _libhbc

LARGE = 5_000_000  # bytes: these take gigabytes of memory, so one at a time


def snapshot(path):
    """{"index" or "index nested": hash}, seconds and peak memory (MB)."""
    start = time.perf_counter()
    f = _libhbc.HBCFile.open(path)
    count = len(f.functions())
    out = {}
    for nested in (False, True):
        for i in range(0, count, 20 if nested and count > 2000 else 1):
            try:
                text = f.decompile(i, nested=nested, clean=False)
            except Exception as e:
                text = f"{type(e).__name__}: {e}"
            out[f"{i} nested" if nested else str(i)] = hashlib.blake2b(
                text.encode("utf-8", "surrogatepass"), digest_size=8).hexdigest()
    peak = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    return out, time.perf_counter() - start, peak / (1 << 20 if sys.platform == "darwin" else 1 << 10)


def opens(path):
    try:
        _libhbc.HBCFile.open(path)
        return True
    except Exception:
        return False


def run(paths, jobs):
    """Yields (path, result of snapshot()), each large file in a process of its own."""
    small = [p for p in paths if os.path.getsize(p) < LARGE]
    large = [p for p in paths if os.path.getsize(p) >= LARGE]
    with ProcessPoolExecutor(jobs) as many, ProcessPoolExecutor(1, max_tasks_per_child=1) as one:
        slow = [one.submit(snapshot, p) for p in large]
        yield from zip(small, many.map(snapshot, small, chunksize=16))
        yield from ((p, r.result()) for p, r in zip(large, slow))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("action", choices=["save", "check"])
    ap.add_argument("file", type=Path)
    ap.add_argument("inputs", nargs="*", type=Path)
    ap.add_argument("-j", "--jobs", type=int, default=min(4, os.cpu_count() or 1))
    args = ap.parse_args()

    if args.action == "save":
        found = {str(p.resolve()) for i in args.inputs for p in (i.rglob("*.hbc") if i.is_dir() else [i])}
        before, paths = {}, sorted(p for p in found if opens(p))
    else:
        before = json.loads(args.file.read_text())
        paths = sorted(before)
    if not paths:
        sys.exit("no input files")

    after, changed, total = {}, 0, 0
    for path, (hashes, seconds, peak) in run(paths, args.jobs):
        after[path] = hashes
        total += len(hashes)
        if os.path.getsize(path) >= LARGE:
            print(f"{path}: {len(hashes)} outputs, {seconds:.1f} s, {peak:.0f} MB")
        if args.action == "check":
            wrong = [k for k in before[path].keys() | hashes.keys() if before[path].get(k) != hashes.get(k)]
            changed += len(wrong)
            if wrong:
                print(f"CHANGED {path}: {len(wrong)}, e.g. {sorted(wrong)[:5]}")
    print(f"{len(paths)} files, {total} outputs" + (f", {changed} changed" if args.action == "check" else ""))
    if args.action == "save":
        args.file.write_text(json.dumps(after))
    return 1 if changed else 0


if __name__ == "__main__":
    sys.exit(main())
