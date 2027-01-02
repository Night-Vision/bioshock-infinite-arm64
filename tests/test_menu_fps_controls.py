#!/usr/bin/env python3
"""Contract test for default-on host-map upload and rejected draw-bypass switch."""
import pathlib

ROOT = pathlib.Path(__file__).resolve().parent.parent
BRIDGE = ROOT / "src" / "recomp" / "thunk_bridge.c"

bridge_txt = BRIDGE.read_text()
fails = []

def require(token, desc, text=bridge_txt):
    if token not in text:
        fails.append(f"thunk_bridge.c missing {desc} ({token})")

# Skip-world wrapper (round 1).
require('getenv("BS_SKIP_WORLD_DRAW")', "BS_SKIP_WORLD_DRAW gate")
require("bs_skip_world_draw_wrap(X86Cpu* cpu)", "skip-world wrapper definition")
require("x86_lookup(0x009cbaf2u)", "original helper lookup before wrapping")
require("x86_register(0x009cbaf2u, bs_skip_world_draw_wrap)", "helper re-registration")
require("cpu->eax = 0u;", "skip returns zero")
require("cpu->esp += 4u;", "cdecl return-address pop on skip")
require("[menu#] ARMED skip-world helper=0x009cbaf2", "skip-world arm log")

# Subdata-map variants: pin tokens inside this one function, not elsewhere in the bridge.
start = bridge_txt.find("static uint32_t thunk_glBufferSubData(")
end = bridge_txt.find("static uint32_t thunk_glFenceSync(", start)
if start < 0 or end <= start:
    fails.append("thunk_bridge.c missing thunk_glBufferSubData slice")
    subdata = ""
else:
    subdata = bridge_txt[start:end]

for token, desc in [
    ('getenv("BS_GLSUBDATA_MAP")', "BS_GLSUBDATA_MAP gate"),
    ('getenv("BS_GLSUBDATA_MAP_MODE")', "mode selector env"),
    ('strcmp(mode, "invalidate-range")', "invalidate-range mode"),
    ('strcmp(mode, "write")', "write mode"),
    ('strcmp(mode, "invalidate-buffer")', "invalidate-buffer mode"),
    ('strcmp(mode, "flush")', "flush mode"),
    ("s_subdata_map = (e && strcmp(e, \"0\") == 0) ? 0 : 1;", "unset/1 on, only 0 opts out"),
    ("static uint32_t s_subdata_access = 0x0002u | 0x0004u;", "default invalidate-range access bits"),
    ("static const char* s_subdata_mode = \"invalidate-range\";", "default invalidate-range mode name"),
    ("strcmp(mode, \"unsync\")", "explicit unsync diagnostic mode"),
    ("s_subdata_access = 0x0002u | 0x0020u;", "explicit unsync/flush access bits"),
    ("s_subdata_access = 0x0002u | 0x0004u;", "invalidate-range access bits"),
    ("s_subdata_access = 0x0002u;", "write access bits"),
    ("s_subdata_access = 0x0002u | 0x0008u;", "invalidate-buffer access bits"),
    ('bs_gl_proc("glMapBufferRange")', "host map resolution"),
    ('bs_gl_proc("glUnmapBuffer")', "host unmap resolution"),
    ('bs_gl_proc("glFlushMappedBufferRange")', "cached flush-range resolution"),
    ("s_flush_range(target, (ptrdiff_t)offset, (ptrdiff_t)size);", "flush before unmap"),
    ("s_map_range(target, (ptrdiff_t)offset, (ptrdiff_t)size, s_subdata_access);", "mode-selected map call"),
    ("memcpy(dst, src, (size_t)size);", "guest bytes copied into host map"),
    ("unmap_ret = (int)s_unmap(target);", "host unmap after copy"),
    ('getenv("BS_GLSUBDATA_SKIP_MAPPED")', "skip-mapped guard env"),
    ("bs_subdata_target_mapped(target)", "skip-mapped guard call"),
    ('getenv("BS_GLSUBDATA_LOG")', "diagnostic log env"),
    ("[subdata#] call=", "first-calls diagnostic"),
    ("[subdata#] summary calls=", "periodic target/size summary"),
    ("[menu#] ARMED subdata-map", "subdata-map arm log"),
    ("[menu#] subdata-map mode=%s", "mode arm log"),
    ('bs_gl_proc("glBufferSubData")', "fallback forwarder"),
]:
    require(token, desc, subdata)

require("pthread_mutex_lock(&g_gl_maps_mu);", "guard locks map registry")
require("g_gl_maps[i].guest_vma && g_gl_maps[i].mapped && g_gl_maps[i].target == target", "guard scans mapped target")

map_at = subdata.find("s_map_range(target, (ptrdiff_t)offset")
fallback_at = subdata.find('s_fn(target, (ptrdiff_t)offset, (ptrdiff_t)size, src)')
if map_at < 0 or fallback_at <= map_at:
    fails.append("thunk_glBufferSubData must try host map before falling back to glBufferSubData")

if fails:
    for f in fails:
        print("FAIL:", f)
    raise SystemExit(1)

print("PASS menu_fps_controls")
