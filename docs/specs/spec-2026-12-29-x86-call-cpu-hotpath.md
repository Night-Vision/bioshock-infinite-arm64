# Spec: Section 5 — `x86_call` CPU Hot-Path & Fog/Water A/B Plan

Date: 2026-12-29
Status: COMPLETE (Targets #1, #2A, #2B, #3A, #3B verified live in `ab4`–`ab8`)
Baseline commit: `4434bc6` (`feat(recomp): add env-gated BS_ALL_PROF=1 all-running-thread Mach sampler`)
Parent specs: `docs/spec-2026-12-24-remaining-compat.md` (Section 5), `docs/spec-2026-12-27-perf-60fps.md`

---

## 1. Testing Seams (Agreed First)

Two existing seams verify every slice; no new test harness is introduced.

1. **Live A/B telemetry seam (primary)**: `./build/x86_trap_runner` run in the same Burial at Sea Episode 2 (`DLCC`) Bathysphere Deluxe foggy/water atrium with fast left/right camera turns under:
   - `BS_ALL_PROF=1 BS_PERF_LOG=1 BS_HITCH_LOG=1 BS_HITCH_PROBE=1`
   - Control baseline: `build/ab3_all_prof_live.log` (commit `4434bc6`, `n=222` gameplay windows, `heavy=82,734` samples):
     - `x86_call`: `9.7%` (`8,033` heavy samples), `_tlv_get_addr`: `2.0%` (`1,651` heavy samples) — **`11.7%` combined**.
     - Sustained foggy/water floor (`hitches=0`): `47.3–48.8 FPS` (`avg=20.5–21.1 ms`, `draws/f=999–1,825`).
     - Gameplay medians: `fps p10=53.3 med=58.6`, `p95 med=17.6 ms`, `p99 med=18.7 ms`.
   - Pass criteria for Target #1:
     - `_tlv_get_addr` drops out of `x86_call` hot samples and combined `x86_call` + `_tlv_get_addr` heavy share drops materially vs `11.7%`.
     - Zero visual regressions (`BS_SHADER_INVARIANT=1` remains default ON), `0` non-zero `glErr`, `0` `[x86] REENTRY FALLBACK`, clean exit `eax=0`.
2. **Offline regression seam (existing)**:
   - `python3 tools/audit_thunk_map.py` -> `problems: 0`.
   - `ctest --test-dir build --output-on-failure` -> all green.

---

## 2. Measured Diagnosis & Decisions Already Settled

1. **`BS_SHADER_INVARIANT=1` stays default ON**: A/B 1 (`build/ab1_no_invariant_live.log`, `BS_SHADER_INVARIANT=0`) caused severe depth-prepass Z-fighting across walls, pillars, trim, and signs, and invalidated Apple's on-disk GL-on-Metal shader cache (`50` compile hitches, `draw=120–235 ms` during load).
2. **`BS_GT_PROF=1` and `BS_RT_PROF=1` both sampled `pthread_main_np()`**: Both reported `77–78%` idle (`__psynch_cvwait` + `__semwait_signal`) because `bs_gl_swap_buffers()` runs on the macOS main thread. `BS_ALL_PROF=1` (`4434bc6`) resolved this blind spot by sampling all `TH_STATE_RUNNING` threads via Mach `task_threads()`.
3. **Top running-thread CPU consumer is `x86_call` + `_tlv_get_addr` (`11.7%`)**:
   - In `src/recomp/recomp_runtime.c:1248–1265`, every fast-path `x86_call()` reads `__thread` variables `g_x86_tls_cache` and `g_x86_tls_cache_gen`, which compile to `bl _tlv_get_addr` calls into `libdyld.dylib` on macOS ARM64.
   - `x86_call()` already indexes `g_x86_hot.bound_cache[bs_cpu_cache_slot(cpu)]` on every call.

---

## 3. Implementation Decisions

### Target #1 (Active): Eliminate `_tlv_get_addr` from `x86_call()`
- **File**: `src/recomp/recomp_runtime.c` only (do **not** modify `src/recomp/x86_arena.h`, avoiding a full 1,500-shard recompile).
- **Design**:
  - Replace `X86Cpu* bound_cache[BS_X86_BOUND_CACHE_CAP]` with `X86BoundSlot bound_cache[BS_X86_BOUND_CACHE_CAP]` containing `{ X86Cpu* cpu; X86TlsCallSlot* call_cache; uint32_t call_cache_gen; }`.
  - Pair `bound_extra[BS_X86_BOUND_EXTRA_CAP]` with `X86TlsCallSlot* bound_extra_cache[BS_X86_BOUND_EXTRA_CAP]`, lazily allocated once via `calloc(X86_TLS_CALL_CACHE_CAP, sizeof(X86TlsCallSlot))` on bind and never freed (preventing any use-after-free across thread exits).
  - Collision invariant: in `bs_x86_bind_thread_cpu(cpu)`, only populate `bound_cache[slot]` if `bound_cache[slot].cpu == NULL || bound_cache[slot].cpu == cpu`. A rare 1-in-256 slot collision leaves the existing owner's slot immutable and falls back to `bound_extra` via `x86_call_slow()`, guaranteeing single-owner lock-free access to `bs->call_cache` and `bs->call_cache_gen` inside `x86_call()`.
  - On `bs_x86_unbind_thread_cpu(cpu)`, clear `bound_cache[slot].cpu = NULL` before clearing `call_cache` / `call_cache_gen`.
  - In `x86_call()`, read `bs->call_cache` and `bs->call_cache_gen` directly from `bs` (no `__thread` accesses) and use `__ATOMIC_RELAXED` for `g_x86_table_gen` on the fast path.

### Target #1 (Verified in `ab4_x86call_notls_atrium_live.log`, commit `24c308a`)
- `_tlv_get_addr` dropped from `2.0%` (`1,651`) to `<0.7%` (out of top 15); combined `x86_call` + `_tlv_get_addr` heavy share dropped from `11.7%` (`ab3`) to `9.1%` (`ab4`).
- Gameplay `<55 FPS` intervals dropped from `13.8%` to `8.8%` (very heavy `>=1100 draws/f`: `25.5%` -> `15.6%`, `p10` `52.2 -> 53.4`, `p25` `54.7 -> 56.2`). Clean exit `eax=0`, `0` `glErr`, `0` `REENTRY FALLBACK`.

### Target #2A (Verified in `ab5_x86call_outline_live.log`, commit `7fa2784`)
- Outlined `x86_call_miss` and `x86_call_reentry_fast` (trimmed `_x86_call` prologue from 4 pairs / 64 B to 2 pairs / 32 B) and widened `X86_TLS_CALL_CACHE_CAP` to `2048` (32 KB).
- `_x86_call` dropped from `9.1%` (`ab4`) to `7.7%` + `1.0%` `x86_call_miss` = **`8.7%` combined** (`-3.0%` cumulative vs `ab3`'s `11.7%`). Clean exit `eax=0`, `0` `glErr`, `0` `REENTRY FALLBACK`.

### Target #2B (Verified in `ab6b_native_lzo_live.log`, commit `b17c8b6`)
- `bs_native_lzo1x_00101cd0` ran cleanly during map load (`214` heavy samples) and dropped completely out of `[all-prof:final]` top 15 (`<0.7%`, down from `1.2%–3.2%`).
- Clean heavy (`hitches=0`, `>=900 draws/f`) FPS floor rose to `53.8–58.5 FPS` (`med=59.5 FPS`, `p95_med=17.2 ms`), `x86_call` + `x86_call_miss` dropped to `7.8%` heavy (`-3.9%` vs `ab3`), clean exit `eax=0`, `0` `glErr`, `0` `REENTRY FALLBACK`.
- `[hitch-probe]` confirmed `compile=0.0ms(0)` on all gameplay hitches, retiring the earlier `BS_SHADER_PROBE=1` Target #3.

### Target #3A (Verified in `ab7_arena_tcache_live.log`, commit `490d60a`)
- `bs_arena_alloc` dropped completely out of `[all-prof:final]` top 15 (`<0.7%`, down from `1.6%` heavy in `ab6b`).
- Across `n=531` gameplay windows (`194,665` samples): `<55 FPS` dropped to `1.9%` (`3.1%` heavy, `8.3%` very heavy), heavy/very-heavy `<50 FPS` hit **`0.0%`**, `p10 = 57.7 FPS` heavy (`med = 59.4 FPS`), `p99_med = 18.5 ms` heavy / `19.3 ms` very heavy, clean exit `eax=0`, `0` `REENTRY FALLBACK`, `0` `glErr`, `0` `[arena]` diagnostics.

### Target #3B (Verified in `ab8_fast_thunks_live.log`, commit `7c627eb`): Direct-Cached Hot Import Stubs & Single-Lookup Thunk Dispatch
- **Files**: `src/recomp/x86_thunk_abi.c`, `src/recomp/recomp_runtime.c` (zero shard recompiles).
- **Diagnosis**: Every import thunk call (`mach_absolute_time`, `malloc`, `free`, `pthread_mutex_lock/unlock`, `gettimeofday`, GL calls) missed `tc[cidx]` in `x86_call`, tail-called `x86_call_miss` (`1.0%` heavy), computed `bs_stub_direct_index()` twice, hit `_tlv_get_addr` for `g_x86_thunk_caller` (and again in `thunk_free` for `g_x86_current_cpu`), and marshaled 12 guest-stack args in `x86_thunk_cdecl_dispatch` (`1.3%` heavy).
- **Design**:
  - Add direct `RecompX86Fn` fast stubs in `src/recomp/x86_thunk_abi.c` for `mach_absolute_time` (`0x013f0236`), `gettimeofday` (`0x013f01e2`), `pthread_main_np` (`0x013f032c`), `malloc` (`0x013f0248`), `free` (`0x013f018e`), `pthread_mutex_lock` (`0x013f033e`), and `pthread_mutex_unlock` (`0x013f034a`), cached directly into `X86BoundSlot::call_cache` (`tc[cidx]`) by `x86_call_miss()` (disabled for `malloc`/`free` when `bs_heap_probe_on != 0`, and bypassed for all fast stubs when `bs_diag_on != 0`).
  - Add `x86_thunk_cdecl_dispatch_fast(cpu, stub_vma, didx)` so all remaining import thunks (OpenGL, etc.) skip the duplicate `bs_stub_direct_index()`.
- **Verified live result (`build/ab8_fast_thunks_live.log`, 56,670 frames / ~16 min playthrough, `heavy=207,528`, `all=377,382`)**:
  - `mach_absolute_time` (`1.3%` in `ab7`) dropped completely out of `[all-prof:final]` top 15 (`<0.7%`).
  - `x86_thunk_cdecl_dispatch` (`1.3%`) -> `x86_thunk_cdecl_dispatch_fast` (`0.9%`, `-31%`); `x86_call_miss` `1.0%` -> `0.9%`. Combined `mach_absolute_time + x86_thunk_cdecl_dispatch* + x86_call_miss` fell from `3.6%` (`ab7`) to `<2.5%` (`1.8%` visible).
  - `bs_arena_alloc` and `x86_sub_00101cd0` (LZO) both remained out of the top 15 (`<0.7%`).
  - Frame rates across 5,198 gameplay 10-frame `[gl-swap]` windows vs `ab3` baseline (comparable heavy draw-call density `df_med=1,252` vs `1,254`):
    - Heavy (`df>=900`, `n=2,094`): `med=59.9 FPS`, `p25=58.9`, `p10=55.3`, `<55 FPS`: `20.4%` -> **`8.9%`** (`-56%`), `<50 FPS`: `4.2%` -> **`1.1%`** (`-74%`), `<40 FPS`: **`0.0%`**.
    - Very heavy (`df>=1100`, `n=1,391`): `med=59.7 FPS`, `p25=57.8`, `<55 FPS`: `25.1%` -> **`13.2%`** (`-47%`), `<50 FPS`: `4.1%` -> **`1.6%`** (`-61%`).
    - Ultra heavy (`df>=1400`, `n=408`): `med=55.6 FPS` (vs `53.9` in `ab3`), `<55 FPS`: `68.5%` -> **`41.4%`**, `<50 FPS`: `10.2%` -> **`4.4%`** (`-57%`).
  - Stability over 56,670 frames / 43.2M GL draws / 31.4M glmap pairs: `glErr=0x0`, `nerrs=0`, `faults=0`, `overlap=0`, `fallback=0`, `wwise(drop=0, underrun=0)`, `reentry_fallback=0`, `arena_diag=0`, `cfdata(uncached=0)`, clean exit `eax=0`.
  - **Section 5 CPU hot-path optimization is closed.** Remaining top CPU samples are irreducible indirect-call dispatch (`x86_call` `7.9%`), macOS GL-on-Metal driver (`iokit_user_client_trap` `5.0%` + `_platform_memmove` `3.1%` + `objc_msgSend` `0.8%`), and thread scheduling/waits (`swtch_pri` `2.2%`, `__psynch_cvwait` `2.2%`).

---

## 4. Out of Scope (Explicitly Refused)

- On-disk OpenGL program binary cache (`ARB_get_program_binary` is absent on Apple OpenGL 4.1; `GL_NUM_PROGRAM_BINARY_FORMATS == 0`).
- Disabling `BS_SHADER_INVARIANT=1` (proven to cause severe Z-fighting and Metal cache invalidation).
- Modifying `src/recomp/x86_arena.h`, `src/recomp/x86_shards/`, or `src/recomp/thunk_table_gen.c`.
- Metal / MoltenVK backend rewrite.
- Always-on stderr logging or speculative optimizations without `[all-prof]` / `[perf]` A/B evidence.
