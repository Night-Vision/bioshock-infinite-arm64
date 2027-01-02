# Steam Mod Ticket 04: 100% Lifter & Import Thunk Coverage

- **Map**: [steam-mod-release-map.md](steam-mod-release-map.md)
- **Label**: `wayfinder:research`
- **Mode**: AFK
- **Status**: **COMPLETE** (2026-12-29) — 100% static lifting (`0` fallbacks) and 100% callable import thunk coverage (`1,047 / 1,047`, `0` unwired)
- **Blocked by**: None

## Question to Decide

How do we close the remaining lifter and import-thunk gaps so `README.md` can **honestly** report 100% lifter and thunk coverage (with zero unexplained stubs or unlifted opcodes)?

## Progress & AFK Research Findings (Verified 2026-12-29)

### 1. Lifter Coverage — **DONE (`100%` lifted, `0` fallbacks)** (`1,612` shards, `100,264` functions)

- **Liftable x86/SSE/x87 opcodes: `100.00%` lifted (`0` unlifted liftable opcodes, `0` reentry fallbacks).**
  - Verified via `python3 tools/auto_relift.py --status`: `100,261 / 100,264` clean functions (`99.997%` raw, `100%` of liftable instructions), `0` reentry fallbacks (`0 site(s) in 0 func(s)`), `3` intentional `ud2`/`int3` assert traps (`0x000524ce`, `0x00f6ae18`, `0x004c3357`), and `553` inline `div`/`idiv` divide-by-zero runtime guards.
  - All `10` former `x86_reentry_fallback()` functions across `7` shards were resolved cleanly in `recomp/lift_x86.py` + `tools/auto_relift.py` and relifted (`a50bd49`, `1092750`, `3913d0c`, `686e106`, `6640ad4`):
    - PIC base spills/copies + intervening instruction scan (`x86_shard_092.c`, `x86_shard_355.c`)
    - `call $+5` ESP delta tracking for clean indirect tail calls (`x86_shard_098.c` ×2)
    - Memory-operand switch bounds + degenerate multi-entry single-target jump tables (`x86_shard_405.c` ×3, `x86_shard_406.c`, `x86_shard_627.c`, `x86_shard_986.c`)

### 2. Import Thunks Coverage (`src/recomp/thunk_table_gen.c` — `1,124` total stubs)

### 2. Import Thunk Coverage — **DONE (`1,047 / 1,047` = `100.0%` callable stubs wired, `0` unwired)**

- Of `1,124` entries in `src/recomp/thunk_table_gen.c`, **`1,047`** are callable `__IMPORT` code stubs (`< 0x01a00000`) and **`77`** are Mach-O `__nl_symbol_ptr` data pointers (`>= 0x01a00000`, bound directly in guest memory).
- **`627`** callable stubs were already wired in `src/recomp/thunk_bridge.c`, `src/recomp/thunk_table_gen.c`, and `src/recomp/x86_thunk_abi.c`.
- The remaining **`420`** callable stubs are now wired in **`src/recomp/thunk_coverage.c`** (registered via `recomp_register_coverage_thunks()` right after `recomp_register_generated_thunks()` and before `thunk_bridge.c`'s custom overrides):
  - **Tier 1 — Real native thunks (`102`):** `zlib` (`5`: `deflateInit2_`, `deflate`, `deflateEnd`, `inflateInit2_`, `inflateReset`), `CommonCrypto` (`1`: `CC_MD5`), `libc/POSIX/stdio/wchar/time/sockets` (`55`), `OpenGL 4.1 Core / ARB / EXT` aliases (`29`), and `libstdc++` `std::string`/`std::wstring` helpers (`11`).
  - **Tier 2 — Audited explicit no-op / unsupported-subsystem shims (`318`):** legacy Carbon/HIToolbox/CoreServices/QuickTime (`92`), CoreFoundation/CFNetwork/SCDynamicStore (`116`), legacy fixed-function / APPLE fence / ARB asm GL & CGL (`36`), CoreGraphics 2D (`24`), IOKit/HID/PowerSources (`24`), ObjC/Blocks/cxa/setjmp (`22`), and `SteamGameServer` (`4`).
- **Mechanical CI enforcement (`tools/audit_thunk_map.py`):**
  - Verified: `audited hand-written registrations; problems: 0` and `callable import coverage: 1047/1047 (100.0%, 0 unwired)`.
