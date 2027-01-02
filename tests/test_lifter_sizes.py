#!/usr/bin/env python3
"""Regression test for Phase-B function-size hints (recomp/lift_x86.py).

The seed list extracted from the shipped shards contains interior/spurious starts
(e.g. 0x000212e0 is followed by a seed at 0x000212e2).  Treating the next seed as the
function end produced 2-byte bodies that truncated a real ctor to its prologue, which
returned with an unbalanced ESP and smashed the caller's stack canary.

Policy under test: skip candidates closer than 0x10 and enforce a 0x100 floor; recursive
disassembly stops at ret/jmp, so over-extending is harmless.
"""
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "recomp"))

import lift_x86 as L  # noqa: E402

SEEDS = ROOT / "build" / "relift_seeds.txt"


def main() -> int:
    if not SEEDS.exists():
        print("SKIP: build/relift_seeds.txt not present (run the re-lift pipeline first)")
        return 0
    L._use_ghidra = False
    L._size_hints = sorted(int(x, 16) for x in SEEDS.read_text().split())
    assert L._size_hints, "empty seed list"

    spurious = 0x000212E0  # next seed is 0x000212E2 -> must not yield a 2-byte body
    size = L.fetch_fn_size(spurious)
    assert size >= 0x100, f"interior-seed policy failed for 0x{spurious:08x}: {size}"

    normal = 0x00144D80  # the PIC-table function used by the other lifter test
    assert L.fetch_fn_size(normal) >= 0x40

    tail = L._size_hints[-1]
    assert L.fetch_fn_size(tail) >= 0x40, "floor not applied at the end of the seed list"

    print("PASS: size-hint policy (skip interior starts, 0x100 floor)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
