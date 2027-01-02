/**
 * thunk_coverage.h — Complete 100% Callable Import Thunk Coverage
 *
 * Covers the remaining 420 callable __IMPORT stubs (< 0x01a00000) not already
 * wired by thunk_table_gen.c, thunk_bridge.c, or x86_thunk_abi.c:
 *   - Tier 1: Real native thunks (zlib, CC_MD5, libc/POSIX/stdio/wchar/time/sockets,
 *             OpenGL 4.1 Core ARB/EXT aliases, libstdc++ string/wstring helpers).
 *   - Tier 2: Audited explicit no-op / unsupported-subsystem shims (Carbon/HIToolbox,
 *             QuickTime, CoreGraphics 2D, IOKit/HID, CF/CFNetwork, legacy GL fixed-function
 *             and APPLE fences, SteamGameServer, ObjC/cxa exception stubs).
 *
 * Registered immediately after recomp_register_generated_thunks() and before
 * thunk_bridge.c's custom overrides so existing hot paths and probes always win.
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void recomp_register_coverage_thunks(void);

#ifdef __cplusplus
}
#endif
