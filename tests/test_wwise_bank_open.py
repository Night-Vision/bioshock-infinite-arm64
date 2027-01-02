#!/usr/bin/env python3
"""Source-contract test for the Wwise bank-open probe (no-sound Task 3, H-B branch).

Pins, in src/recomp/thunk_bridge.c:
  * the env gate `getenv("BS_WWISE_BANK_LOG")` present exactly once (probe is gated,
    nothing leaks into the default path),
  * the `[wwise-bank]` prefix on the FSOpenFork log line,
  * the probe site inside thunk_FSOpenFork (before the save-root rewrite / fopen).
H-B deferral (Task 2 stop-branch, reviewer-confirmed): the guest enumerates BANKS (334
entries) then NEVER calls FSOpenFork for any .bnk, so there is no fix line to pin \u2014 the
next probe is guest-side (trace shard callers of FSOpenFork stub 0x013ef8dc / UXAK
bank-load delegate). This test asserts the probe only; the deferral is recorded in
HANDOFF Round 183. Mixer (audio_coreaudio.c) is untouched by this change.

Standalone: python3 tests/test_wwise_bank_open.py [thunk_bridge.c]
"""
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
BRIDGE = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "src" / "recomp" / "thunk_bridge.c"
text = BRIDGE.read_text()

GATE = 'getenv("BS_WWISE_BANK_LOG")'
PREFIX = '"[wwise-bank] FSOpenFork(\'%s\', fork=\'%s\', perm=%u)\\n"'

fails = []

n_gate = text.count(GATE)
if n_gate != 1:
    fails.append(f"env gate {GATE!r} must appear exactly once, saw {n_gate}")

if text.count('"[wwise-bank]') != 1:
    fails.append("'[wwise-bank]' prefix must appear exactly once")

if PREFIX not in text:
    fails.append(f"probe log line drifted (missing {PREFIX!r})")

fn = text.index("static int32_t thunk_FSOpenFork(")
gate_at = text.index(GATE)
log_at = text.index('"[wwise-bank]')
rewrite_at = text.index("bs_rewrite_save_root(original", fn)
if not (fn < gate_at < log_at < rewrite_at):
    fails.append("probe Must sit inside thunk_FSOpenFork before the save-root rewrite")

if fails:
    for f in fails:
        print(f"FAIL {f}")
    print(f"FAIL wwise_bank_open ({len(fails)})")
    raise SystemExit(1)

print("PASS wwise_bank_open")
