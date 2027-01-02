#!/usr/bin/env python3
"""Source-contract test: FSRef host slot table (plan Task 2).

Pins in src/recomp/thunk_bridge.c:
  * bs_fsref_set and bs_fsref_path both use g_fsref_mu (pthread_mutex_lock/unlock),
  * bs_fsref_set no longer calls bs_arena_alloc (guest-arena leak removed),
  * bs_fsref_path copies into the caller buf and returns buf (no slot aliasing),
  * table sized via BS_FSREF_MAX, BS_FSREF_MAGIC 0x46535246u retained,
  * R183 probe untouched: BS_WWISE_BANK_LOG / [wwise-bank] exactly once each.

Standalone: python3 tests/test_fsref_table.py [thunk_bridge.c]
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
BRIDGE = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "src" / "recomp" / "thunk_bridge.c"
text = BRIDGE.read_text()

def extract_fn(name):
    m = re.search(r"static\s+[^;{]*?\b" + re.escape(name) + r"\s*\([^;{]*?\)\s*\{", text)
    assert m, f"function not found: {name}"
    brace = text.index("{", m.end() - 1)
    depth = 0
    for i in range(brace, len(text)):
        if text[i] == "{": depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0: return text[m.start():i + 1]
    raise AssertionError(f"unterminated function: {name}")

set_fn = extract_fn("bs_fsref_set")
path_fn = extract_fn("bs_fsref_path")

fails = []

for label, fn in (("bs_fsref_set", set_fn), ("bs_fsref_path", path_fn)):
    if "pthread_mutex_lock(&g_fsref_mu)" not in fn or "pthread_mutex_unlock(&g_fsref_mu)" not in fn:
        fails.append(f"{label} must lock/unlock g_fsref_mu")

if "bs_arena_alloc" in set_fn:
    fails.append("bs_fsref_set must not call bs_arena_alloc (leak removed)")

if "g_fsref_paths[slot]" not in set_fn or "snprintf(g_fsref_paths[slot]" not in set_fn:
    fails.append("bs_fsref_set must copy into g_fsref_paths[slot]")

if 'snprintf(buf, buf_sz, "%s", g_fsref_paths[slot])' not in path_fn or "return buf" not in path_fn:
    fails.append("bs_fsref_path must copy into caller buf and return buf")

if "bs_arena_ptr" in path_fn:
    fails.append("bs_fsref_path must not return arena slot storage")

if "BS_FSREF_MAX" not in text or "0x46535246u" not in text:
    fails.append("BS_FSREF_MAX / BS_FSREF_MAGIC defines drifted")

if text.count('getenv("BS_WWISE_BANK_LOG")') != 1 or text.count('"[wwise-bank]') != 1:
    fails.append("R183 probe pin drifted (BS_WWISE_BANK_LOG/[wwise-bank] must appear exactly once)")

if fails:
    for f in fails: print(f"FAIL {f}")
    print(f"FAIL fsref_table ({len(fails)})")
    raise SystemExit(1)

print("PASS fsref_table")
