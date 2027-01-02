# Spec: 60 FPS Performance Pass (2026-12-27)

## Context & Decisions Already Made

This spec collapses the performance baseline and agreed scope from [`docs/wayfinder-perf-60fps.md`](wayfinder-perf-60fps.md) and [`docs/spec-2026-12-24-remaining-compat.md`](spec-2026-12-24-remaining-compat.md) into a single buildable performance pass on the existing SDL2/OpenGL bridge.

Verified baseline (`b1ee7e8` / `a58953d`, `X86_ALARM=0 BS_PERF_LOG=1`, 14,800 frames, 6 `perf_watch` bursts / 23,116 active samples):
- **Frame rate / pacing**: `32.5 FPS` avg (`30.8 ms`), `p95 = 34.7 ms`, `p99 = 38.3 ms`, `12` hitches, `1,047` draws/frame, `243.25 MB/s` GL upload, `glErr=0x0`, clean exit `eax=0`.
- **Top active CPU hotspots**:
  - `x86_call` (`13.74%`) + `_tlv_get_addr` (`1.21%`): per-call `g_x86_current_cpu` TLS save/restore (`src/recomp/recomp_runtime.c:1081`) and `x86_lookup_inline` on every direct guest-to-guest call.
  - `_sigtramp` (`5.00%`) + `__mprotect` (`3.79%`) = **`8.79%`** (exceeds the `5%` trigger from `docs/spec-2026-12-24-remaining-compat.md` Item 5.2): `15,568` faults/s and `14,982` unmaps/s (`5.25M` faults / `5.02M` maps = `1.045` faults/map), driven by `gen_memcpy` writing into `mprotect`-guarded `glMapBuffer` staging pages (`src/recomp/thunk_bridge.c:13899`).
  - `iokit_user_client_trap` (`6.50%`) + `_platform_memmove` (`5.92%`) + `objc_msgSend` (`1.29%`): GPU command submission, GL buffer copies, and OpenGL-on-Metal driver state overhead.
  - `x86_thunk_cdecl_dispatch` (`3.79%`) and `x86_sub_00101cd0` (`3.49%`, peaks at `6.6%` via `x86_call_reentry`).
  - `__psynch_mutexwait` (`2.02%`) + `__gettimeofday` (`1.60%`, peaks at `6.4%` via `thunk_pthread_cond_timedwait`).
  - `CFDataGetBytePtr` cache (`src/recomp/thunk_bridge.c:66, 3449`): `9,049` calls, `0` hits, `9,049` arena allocations (`42.0 MB`), `8,985` uncached after the 64-entry table saturates; `bs_arena_alloc` at `0.99%`.

## Destination Metrics

- **Sustained gameplay**: `>= 60 FPS` avg (`< 16.7 ms` frame time), `p95 < 20 ms`, `0` steady-state hitches.
- **Fault overhead**: Combined `_sigtramp` + `__mprotect` `< 2%` active CPU.
- **Correctness**: `glErr=0x0`, clean exit (`eax=0`), zero regressions in unit/contract tests.

## Testing Seam (Agreed Before Implementation)

All changes under this spec are verified through a **single top-level runner + existing test-suite seam** (no new test frameworks):

1. **Runtime & profiling seam**:
   - Smoke: `X86_ALARM=45 BS_PERF_LOG=1 ./build/x86_trap_runner`
   - Gameplay + sampling: `X86_ALARM=0 BS_PERF_LOG=1 ./build/x86_trap_runner` paired with `./tools/perf_watch.sh`
   - Assertions: `[perf]` (`fps`, `avg`, `p95`, `hitches`), `[glmap]` (`faults/s`, `unmaps/s`, `glErr=0x0`), `[cfdata]` (hit rate / arena churn), clean exit (`eax=0`), and `sample` active CPU breakdown.
2. **Existing offline contract & regression suite**:
   - `python3 tools/audit_thunk_map.py` (`problems: 0`)
   - `python3 -m unittest -v tests/test_auto_relift.py`
   - `ctest --test-dir build --output-on-failure -E integration_smoke`

## Implementation Slices

Each slice maps to an open decision in [`docs/wayfinder-perf-60fps.md`](wayfinder-perf-60fps.md) and must be measured against the seam above before moving to the next slice:

1. **GL Write-Watch Replacement (`src/recomp/thunk_bridge.c`, `src/recomp/thunk_table_gen.c`) — VERIFIED LIVE (`21eee64`, `build/slice1_90s.log`)**:
   - Profile verification across all 6 `perf_watch` captures showed `1,528 / 1,528 (100.0%)` of call-graph `_sigtramp` write-watch faults originated in `gen_memcpy` writing into `PROT_READ` 4 MiB GL shadow buffers.
   - Added a permanently-RW host mirror (`GlWatchSlot.mirror`) + exact touching/overlapping byte-range tracker (`bs_gl_mirror_record_range`, `bs_gl_watch_try_memcpy`) intercepted in `gen_memcpy` with full hybrid fallback in `bs_gl_watch_handle_fault` for any direct lifted-x86 stores; env-gated opt-out `BS_GLMAP_MIRROR=0` for clean A/B comparison, plus `mirror=` telemetry in `[gl-swap]`.
   - **Live result (`build/slice1_90s.log`, 4,610 frames, clean 90s exit)**: `faults/s=0` (`0` faults across `2,270,895` maps, `100.00%` mirror hit rate), heavy gameplay (`>=700 draws/f`, avg `1,050 draws/f`) jumped from `32.5 FPS` (`30.8 ms`) to **`57.3 FPS` (`17.5 ms`)**, upload bandwidth dropped `5.7x` (`243.25 MB/s` -> `42.39 MB/s`), `glErr=0x0`.
2. **Direct Call Dispatch & Per-Call TLS Elimination (`src/recomp/recomp_runtime.c`, `src/runner/x86_trap.c`, `src/recomp/thunk_bridge.c`) — VERIFIED LIVE (`ad6624d`, `build/slice2_90s.log`)**:
   - Bind `g_x86_current_cpu` once at thread entry (`bs_x86_bind_thread_cpu` / `bs_x86_unbind_thread_cpu` in `x86_trap.c` and `guest_thread_trampoline`), packing `slow_flags` + `bound_cpu0/1` into a single hot cache line (`g_x86_hot`) so `x86_call` eliminates per-call `_tlv_get_addr` on main and worker threads while preserving save/restore semantics for unbound/temporary `X86Cpu` frames (e.g., `qsort` callbacks).
   - Replaced the per-call 1024-bit bloom filter and 10 separate diagnostic/env/audit global loads with a 4-byte `flags` field inside `RecompSlot`'s existing padding (`sizeof(RecompSlot) == 16`, marking `RECOMP_SLOT_SPECIAL` and `RECOMP_SLOT_THUNK_RANGE` at registration time) and a single `g_x86_hot.slow_flags` check, outlining all slow/collision/thunk paths to `x86_call_slow`.
   - **Live result (`build/slice2_90s.log`, 27,640 frames / 8+ min playthrough)**: Normal heavy gameplay (`~1,125 draws/f`, `61,000 unmaps/s`, `67 MB/s`) reached locked **`60.0 FPS` (`16.7 ms` avg, `16.7 ms` p95, `0` hitches)** with `0` faults across `16,043,391` GL maps (`100.00%` mirror hit rate) and `glErr=0x0` (`250/498` perf windows at `58–60+ FPS`).
   - **Remaining water/particle & streaming bottlenecks observed**: High-particle/water bursts (`1,685–2,192 draws/f`, `1,000–1,430 unmaps/f`, `~1.57 MB/frame` dynamic uploads) dropped to `40–47 FPS` (`21.4–25.2 ms/frame`); streaming loads hit `250–440 ms` hitches alongside `CFDataGetBytePtr` (`20,039` calls, `0` hits, `94.3 MB` leaked guest arena RAM).
3. **Timedwait `gettimeofday` & Mutex Contention (`src/recomp/thunk_bridge.c`)**:
   - Identify the guest caller driving `thunk_pthread_cond_timedwait -> __gettimeofday` (`1.60%` avg / `6.4%` peak) and `__psynch_mutexwait` (`2.02%`) and remove redundant wall-clock syscalls or tight polling without breaking audio/frame pacing.
4. **Hot Re-Entry Loop `x86_sub_00101cd0` (`recomp/lift_x86.py`)**:
   - Inspect why `x86_sub_00101cd0` (`3.49%` avg / `6.6%` peak) executes through `x86_call_reentry`; if backed by a static jump/switch table, lift it cleanly in `recomp/lift_x86.py`.
5. **Water/Particle GL Hot-Path & `CFDataGetBytePtr` Leak Fix (`src/recomp/thunk_bridge.c`) — VERIFIED LIVE (`0fbe06a`, `build/slice3_water.log`)**:
   - Added `GlWatchSlot.has_fault` so `bs_gl_watch_try_memcpy` and `thunk_glUnmapBuffer` skip per-page `dirty_bits` atomic scans/exchanges (`~245k` `ACQ_REL` RMWs/s) when `faults == 0`, and tracked `g_gl_maps_used` high-water mark (`2` slots vs 64-slot linear scan) in `thunk_glMapBufferRange` / `thunk_glUnmapBuffer` / `thunk_glFlushMappedBufferRangeAPPLE`.
   - Cached 44 hot per-draw / water / particle / FBO / occlusion-query / sync `bs_gl_proc` function pointers (`glViewport`, `glFramebufferTexture2D`, `glFramebufferRenderbuffer`, `glDrawBuffers`, `glClearBuffer*`, `glTexParameter*`, `glSamplerParameter*`, `glBeginQuery`/`EndQuery`/`GetQueryObjectuiv`, `glFenceSync`/`ClientWaitSync`/`DeleteSync`, `glDepthRange`, `glGetError`, etc.).
   - Replaced the saturating 64-entry `g_cfdata_cache` (`0` hits / `94.3 MB` leaked over 8 min) with O(1) `g_handle_cfdata_vma[MAX_GUEST_HANDLES]` that frees the guest arena copy on `thunk_CFRelease` / `bs_handle_free`.
   - **Live result (`build/slice3_water.log`, 7,960 frames, `perf_watch` 2 captures / 10,529 active samples)**:
     - `CFDataGetBytePtr` leak closed: `calls=9395 freed=8927 (95.0%) uncached=0`, `glErr=0x0`, `faults=0` across `4,110,691` GL maps.
     - Heavy gameplay (`>=700 draws/f`, `n=51`): `53.5 FPS` avg (`56.7` median, peaks `59.7 FPS` / `0` hitches); sustained water-standing windows (`~1,065–1,205 draws/f`) sat at `40.6–41.3 FPS` (`24.2–24.6 ms/frame`), with one `1,515 draws/f` spike at `29.8 FPS`.
     - **New dominant bottleneck exposed by `perf_watch`**: `x86_call_slow` took **`14.38%`–`17.05%`** of active CPU (`+ ~4%` in `bs_is_special_vma` / `recomp_has_thunk` / `bs_check_memrange` / `_tlv_get_addr` = **`~20%`** total). Cause: BioShock Infinite spawns 15+ threads before the hottest UE3 worker (`Thread_3168025`, `4,474` hits vs `879` on main), so it landed in `bound_extra[]` (past `bound_cpu0/1`) and missed `x86_call()`'s fast path on 100% of calls.
6. **Multi-Thread `x86_call` Fast-Path Promotion (`9a94eea`, VERIFIED LIVE `build/slice4_water.log`) & Collision/Thunk Fast-Path + CoreGraphics Mouse Fix (`src/recomp/recomp_runtime.c`, `src/platform/gl_context_sdl2.c`, `src/recomp/thunk_bridge.c`)**:
   - Expanded `g_x86_hot` to 4 hot bound-CPU slots (`bound_cpu0..3`) + `bs_x86_promote_hot_cpu()`.
   - **Live result (`build/slice4_water.log`, 4,800 frames, `build/perf_watch_20261227_214852_0.txt`, 4,179 active samples)**:
     - Water windows (`>=1,000 draws/f`, `n=21`) jumped from `40.6–41.3 FPS` (`24.2–24.6 ms`) to **`56.9 FPS` avg (`58.5` median, `17.75 ms` avg)**, with steady-state water (`1,140–1,145 draws/f`, `~50 MB/s`) at **`58.3–58.5 FPS` (`17.1–17.2 ms` avg, `18.7–18.8 ms` p95, `0` hitches)**, `faults=0`, `glErr=0x0`, `CFData` `94.8%` freed (`uncached=0`).
     - `perf_watch` revealed `x86_call_slow` still took **`907` / `4,179` active samples (`21.70%`)** (`4,602` recursive stack hits vs `1,434` in `x86_call`): `g_x86_table` at `1<<18` (51.9% load) had a **`26.1%` probe-0 collision miss rate** (~35,500 functions), and `x86_call()` only checked probe 0 and sent all thunks to `x86_call_slow()`.
   - **Follow-up fixes (`e766a82`, `803c5a9`, VERIFIED LIVE `build/slice5_water.log`, 27,540 frames / 489 `[perf]` windows, clean exit `eax=0`)**:
     - Bumped `RECOMP_TABLE_CAP` to `1<<19` (`524,288` slots, 26% load, `86.9%` probe-0 hits, max probe `10`), added tight inline linear probing in `x86_call()`, and moved fast-path import thunk dispatch (`0x013ec000..0x01406000`) into `x86_call()` so hot lifted calls and thunks never hit `x86_call_slow()`.
     - Fixed 180°/360° yaw mouse clamp (`e766a82`): removed `SDL_SetWindowGrab` (which clipped the cursor to the 1280×720 window rect in `sdl2-compat`/`SDL3`, causing the 180° clamp) and called macOS `CGAssociateMouseAndMouseCursorPosition(!enabled)` directly in `bs_gl_set_relative_mouse()` to bypass SDL3's `isMovingOrFocusClickPending` skip.
     - **Live result (`build/slice5_water.log`)**: Unrestricted 360°+ camera rotation, `glErr=0x0`, `0` faults across `12,060,420` GL maps (`100%` mirror hit rate), `CFData` `97.3%` freed (`14,866 / 15,286`, `uncached=0`). Gameplay (`>=300 draws/f`, `n=385`): **`57.9 FPS` avg (`58.7` median, `17.32 ms` avg, `18.77 ms` p95 avg / `17.40 ms` p95 med, `85%` 0-hitch)**; heavy (`>=700 draws/f`, `n=149`): **`57.6 FPS` avg (`58.9` median, `17.44 ms` avg, `19.62 ms` p95 avg)**; water (`>=1,000 draws/f`, `n=52`, `1,208 draws/f`): **`55.1 FPS` avg (`18.29 ms`)**; extreme bursts (`>=1,400 draws/f`, `n=7`, `1,515 draws/f`): **`50.8 FPS` avg (`19.70 ms`, up from `29.8 FPS` in `slice3_water.log`)**.
   - **Section 5 CPU Hot-Path Closeout (`7c627eb`, `dfe84e4`, VERIFIED LIVE `build/ab8_fast_thunks_live.log`, 56,670 frames / ~16 min, clean exit `eax=0`)**:
     - See [`docs/spec-2026-12-29-x86-call-cpu-hotpath.md`](spec-2026-12-29-x86-call-cpu-hotpath.md) (`Status: COMPLETE`): eliminated `x86_call` lookup + thunk dispatch overhead via direct-cached hot import stubs (`7c627eb`), single-lookup `x86_call_miss`, and thread-bound CPU promotion.
     - **Live result (`build/ab8_fast_thunks_live.log`, `all=377,382` / `heavy=207,528` samples)**: `x86_call` down to `7.9%`, `x86_call_miss` `0.9%`, `x86_thunk_cdecl_dispatch_fast` `0.9%` (`mach_absolute_time`, `bs_arena_alloc`, `x86_sub_00101cd0` all `<0.7%`). Gameplay (`df>=200`, `n=5,198`): `med=58.7 FPS`, `p10=56.3`, `<55=5.0%` (vs `14.3%` in `ab3`), `<50=0.8%` (vs `2.9%`); heavy (`df>=900`, `n=2,094`): `med=59.9`, `p10=55.3`, `<55=8.9%` (vs `20.4%`), `<40=0.0%`; ultra-heavy (`df>=1400`, `n=408`): `med=55.6` (vs `53.9`), `<55=41.4%` (vs `68.5%`), `<50=4.4%` (vs `10.2%`). Zero GL errors (`glErr=0x0`, `nerrs=0`, `43.2M` draws), `31.4M` GL map pairs (`faults=0 overlap=0 fallback=0`), `wwise(drop=0 underrun=0)`, `cfdata(calls=11274 freed=10760 uncached=0)`, `reentry_fallback=0`.
7. **Low-Risk macOS Overhead Audit (SDL2/Carbon bridge) — DONE**:
   - Confirmed `thunk_CGMainDisplayID` (`src/recomp/thunk_bridge.c:2596`) already returns constant `0x042b0000u` (zero per-frame CoreGraphics syscalls).
   - Added `bs_gl_apply_macos_window_shadow()` in `src/platform/gl_context_sdl2.c` (called on init and fullscreen transitions) to invoke `-[NSWindow setHasShadow:NO]` on borderless fullscreen windows via `SDL_GetWindowWMInfo` + `dlsym` (`objc_msgSend`), removing unnecessary WindowServer drop-shadow compositing without adding link dependencies.

## Out of Scope (Explicitly Refused / Deferred)

- **Replacing OpenGL with a native Metal GL layer** (e.g., adopting `32Silicon`'s `src/mgl/` or building a custom Metal renderer): Deferred until CPU/fault bottlenecks in Slices 1–5 are measured and an explicit architecture decision is made.
- **Hand-editing generated shards (`src/recomp/x86_shards/`)**: All shard changes must go through `recomp/lift_x86.py` and `tools/auto_relift.py`.
- **Modifying `GameData` or committing Steam assets**: Forbidden; use `BS_ASSET_OVERRIDE` only.
- **Always-on stderr logging**: `BS_PERF_LOG`, `BS_HITCH_LOG`, and `X86_CALL_AUDIT` remain env-gated and silent when unset.
- **Touching unrelated uncommitted files** (`.gitignore`, `README.md`, `plan.md`, `docs/superpowers/plans/...`): Never stage or modify them.
