#!/usr/bin/env python3
"""Source-contract test: _CFBundleGetFunctionPointerForName synthetic libc thunks (plan Task 3).

Pins in src/recomp/thunk_bridge.c:
  * 0x01404dc2u registered to thunk_CFBundleGetFunctionPointerForName (last-wins over
    DEF_STUB 916 in thunk_table_gen.c; bridge registration must not touch the gen file),
  * all 6 symbol names (fopen, open, unlink, stat$INODE64, mkdir, chdir) mapped to
    synthetic VMAs in the verified-unused block 0x0F100000..0x0F100050, each x86_register'd,
  * bs_cf_fopen returns via bs_handle_intern (gen_fopen convention so gen_fread/gen_fclose accept it),
  * unmapped names return 0u with the [cfbundle-fn] log env-gated on BS_CFBUNDLE_FN_LOG only,
  * R183 pin intact: BS_WWISE_BANK_LOG / [wwise-bank] exactly once each.

Standalone: python3 tests/test_cfbundle_fn_ptr.py [thunk_bridge.c]
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
BRIDGE = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "src" / "recomp" / "thunk_bridge.c"
text = BRIDGE.read_text()
fails = []

def check(cond, msg):
    if not cond:
        fails.append(msg)

def count(needle):
    return text.count(needle)

# --- registration: exact VMA -> thunk, exactly once in bridge ---
check(count("recomp_register(0x01404dc2u, (void*)thunk_CFBundleGetFunctionPointerForName)") == 1,
      "0x01404dc2u must be registered to thunk_CFBundleGetFunctionPointerForName exactly once")

# --- synthetic VMA block definitions ---
for macro, vma in [("BS_CFBUNDLE_FN_FOPEN", "0x0F100000u"), ("BS_CFBUNDLE_FN_OPEN", "0x0F100010u"),
                   ("BS_CFBUNDLE_FN_UNLINK", "0x0F100020u"), ("BS_CFBUNDLE_FN_STAT64", "0x0F100030u"),
                   ("BS_CFBUNDLE_FN_MKDIR", "0x0F100040u"), ("BS_CFBUNDLE_FN_CHDIR", "0x0F100050u")]:
    check(f"#define {macro}" in text and vma in text, f"{macro} must be defined as {vma}")

# --- x86_register for all 6 synthetic VMAs ---
for macro, fn in [("BS_CFBUNDLE_FN_FOPEN", "bs_cf_fopen"), ("BS_CFBUNDLE_FN_OPEN", "bs_cf_open"),
                  ("BS_CFBUNDLE_FN_UNLINK", "bs_cf_unlink"), ("BS_CFBUNDLE_FN_STAT64", "bs_cf_stat_inode64"),
                  ("BS_CFBUNDLE_FN_MKDIR", "bs_cf_mkdir"), ("BS_CFBUNDLE_FN_CHDIR", "bs_cf_chdir")]:
    check(f"x86_register({macro}, {fn})" in text, f"{fn} must be x86_register'd at {macro}")

# --- name mapping in thunk_CFBundleGetFunctionPointerForName ---
m = re.search(r"static uint32_t thunk_CFBundleGetFunctionPointerForName\b.*?^}", text, re.S | re.M)
check(m is not None, "thunk_CFBundleGetFunctionPointerForName definition missing")
body = m.group(0) if m else ""
for name, macro in [("fopen", "BS_CFBUNDLE_FN_FOPEN"), ("open", "BS_CFBUNDLE_FN_OPEN"),
                    ("unlink", "BS_CFBUNDLE_FN_UNLINK"), ("stat$INODE64", "BS_CFBUNDLE_FN_STAT64"),
                    ("mkdir", "BS_CFBUNDLE_FN_MKDIR"), ("chdir", "BS_CFBUNDLE_FN_CHDIR")]:
    check(f'strcmp(n, "{name}")' in body and f"return {macro}" in body, f"name {name!r} must return {macro}")
check("bs_handle_get(name_h)" in body, "name must be extracted via bs_handle_get(name_h)")
check("CFStringGetCString" in body and "kCFStringEncodingUTF8" in body, "name must decode via CFStringGetCString UTF8")
check('nm[0] == \'_\'' in body, "leading '_' must be stripped if passed")
check("pthread_once" in body, "synthetic registration must be lazy via pthread_once")
check("return 0u" in body, "unmapped names must return 0u")

# --- env-gated log: BS_CFBUNDLE_FN_LOG only ---
check(count("BS_CFBUNDLE_FN_LOG") == 1, "BS_CFBUNDLE_FN_LOG must gate exactly once (the new log env)")
check("[cfbundle-fn] CFBundleGetFunctionPointerForName('%s') -> NULL" in body, "exact [cfbundle-fn] NULL log line required")
check('getenv("BS_CFBUNDLE_FN_LOG")' in body, "log must be gated on getenv(BS_CFBUNDLE_FN_LOG)")

# --- handle convention reuse: bs_cf_fopen interns via bs_handle_intern (gen_fopen) ---
mf = re.search(r"static void bs_cf_fopen\b.*?^}", text, re.S | re.M)
check(mf is not None and "bs_handle_intern(f)" in mf.group(0), "bs_cf_fopen must return bs_handle_intern(f) (gen_fopen convention)")

# --- stat64 108-byte layout pins (reference stat_to_guest inode64 branch) ---
ms = re.search(r"static void bs_cf_stat_inode64\b.*?^}", text, re.S | re.M)
sbody = ms.group(0) if ms else ""
check("memset(g, 0, 108)" in sbody, "stat64 buffer must be zeroed to 108 bytes")
for off in [0, 4, 6, 8, 16, 20, 24, 60, 68, 76]:
    check(f"g + {off}" in sbody, f"stat64 field at offset {off} missing")

# --- R183 pin intact ---
check(count("BS_WWISE_BANK_LOG") == 1 and count("[wwise-bank]") == 1,
      "R183 probe pin drifted (BS_WWISE_BANK_LOG/[wwise-bank] must appear exactly once)")

if fails:
    print("FAIL cfbundle_fn_ptr:")
    for f in fails:
        print(f"  - {f}")
    sys.exit(1)
print("PASS cfbundle_fn_ptr: 0x01404dc2u -> thunk_CFBundleGetFunctionPointerForName; 6 names mapped to synthetic VMAs; BS_CFBUNDLE_FN_LOG gated; R183 pin intact")
