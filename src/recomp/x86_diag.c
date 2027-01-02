/**
 * x86_diag.c - non-LTO diagnostics drop box.
 *
 * Why this file exists (P0, 2026-12-05). src/recomp/recomp_runtime.c compiles with
 * -flto=thin and shares the ThinLTO import graph with the 1,567 shard modules, so editing
 * it changes every shard module's import hash and forces a full 258 MB relink. Measured:
 *   arm A  edit recomp_runtime.c          -> 1,441 new build/lto_cache files, 171.9 s wall
 *   arm B  touch src/runner/x86_trap.c    ->     0 new build/lto_cache files,   1.4 s wall
 * So new probes live here: this TU is part of port_engine but is not in the -flto set, and
 * x86_call reaches it through one predictable branch. Editing this file costs ~1.5 s.
 *
 * Usage: BS_ASYNC_LOG=1 enables the async-I/O probes; BS_DIAG=1 enables this file's probes
 * without the verbose [async] logging. Add a probe as a static function called from
 * bs_diag_on_call; iterate by editing only this file.
 */
#include "recomp_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <time.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <mach/mach_time.h>

int bs_diag_on = 0;          /* read in x86_call's hot path: one load + predictable branch */
int bs_heap_probe_on = 0;     /* BS_HEAP_PROBE=1: one load + predictable branch in malloc/free thunks */
static int s_async_log = 0;
static int s_force_enabled = 0;
static uint64_t s_force_close_tick = 0ull;
static int s_ui_probe = 0;
static int s_config_probe = 0;
static int s_gfx_life_probe = 0;
static int s_gfx_range = 0;
static int s_notify_enabled = 0;
static uint64_t s_notify_tick = 0ull;
static int s_drawgate = 0;
static int s_force_draw = 0;
static int s_force_draw2 = 0;
static int s_moviereg = 0;
static int s_drawcall = 0;
static int s_drawflag = 0;
static int s_force_visible = 0;
static int s_render_probe = 0;
static int s_glwho = 0;
static int s_displist = 0;
static int s_moviedef = 0;
static int s_gotoframe = 0;
static int s_dlistpop = 0;
static int s_displaywalk = 0;
static int s_dlclass = 0;
static int s_clipctor = 0;   /* BS_CLIPCTOR=1: movie-clip ctor hits + per-character vtable/+0x78 */
static int s_flowprobe = 0;  /* BS_FLOWPROBE=1: does anything call PlayFlow at boot? */
static int s_zeroprobe = 0;  /* BS_ZEROPROBE=1: is the object block zeroed before the class ctor? */
static int s_flowobj = 0;    /* BS_FLOWOBJ=1: the screen-flow object census (C11) */
static int s_supplyflow = 0; /* BS_SUPPLYFLOW=1: one gated PlayFlow call (P12 Task 2) */
static int s_gameplayers = 0;/* BS_GAMEPLAYERS=1: sample the transition gate's four dwords */
static int s_mgrscan = 0;    /* BS_MGRSCAN=1: gate sample + scan for a live UXScreenManager */
static int s_handdraw = 0;   /* BS_HANDDRAW=1: hand-call GFxGenericCharacter::Display on live characters */
static int s_objvp = 0;      /* BS_OBJVP=1: census live characters by vptr class */
static int s_gendraw = 0;    /* BS_GENDRAW=1: call Display on live GFxGenericCharacter objects */
static int s_fxgate = 0;     /* BS_FXGATE=1: count the live GFx render gate */
static int s_pgate = 0;      /* BS_PGATE=1: engine-init player gate, sequence tick, throw order */
static int s_seqarr = 0;     /* BS_SEQARR=1: census USeqEvent_Sequence / USequence instances */
static int s_movielist = 0;  /* BS_MOVIELIST=1: read the real FGFxEngine's movie list */
static int s_rhi3 = 0;       /* BS_RHI3=1: count the three RHI draw wrappers + DrawIndexedTriList */
static int s_gldraw = 0;     /* BS_GLDRAW=1: GL state rows at draw entries and at swap */
static int s_vbuf = 0;       /* BS_VBUF=1: deep samples of a40ba/a3fa6 with vertex data */
static int s_varray = 0;     /* BS_VARR=1: client-side vertex/colour arrays of a40ba */
static int s_saveload_on = 0;/* BS_SAVELOAD=1: who requests the save load and with what name */
static void r3_ensure_alarm(void);   /* defined with the BS_RHI3 group below */

/* ---- GEngine accessor, used by every group that reads GamePlayers ----------------------
 * 0x01a3d5a4 holds a POINTER to the UGameEngine object; the object is one more dereference
 * away. The gate at 0x00b42984 does exactly two:
 *   b42984: movl 0x1a3d5a4, %eax   ; eax = &slot
 *   b42989: movl (%eax), %ecx      ; ecx = GEngine  <-- the second dereference
 *   b4298b: cmpl $0x0, 0x1b4(%ecx) ; GamePlayers.Num
 * Three probes (P14, P20, P34) read only the slot, so they indexed +0x1b0/+0x1b4 off
 * 0x01c543e0 -- a zeroed __DATA address -- and reported 0 for objects that were never there.
 * P14's own log (engine=0x01c543e0) is the proof. Every site that wants the OBJECT goes
 * through this helper; a null slot yields 0 rather than dereferencing address 0. */
#define BS_GENGINE_SLOT 0x01a3d5a4u
static uint32_t bs_gengine(void) {
    const uint32_t e = MEM32(BS_GENGINE_SLOT);
    return e ? MEM32(e) : 0u;
}

static int s_vpvt = 0;
static int s_menuobj = 0;

/* BS_LOADUI=1: implemented loading-screen close slots, the loading-movie INSTALL
 * slot, viewport fields, and a tick-150-220 movie-event window. */
static int s_loadui = 0;

/* P19-e8: runtime vtable +0xe8 patch experiment (BS_PATCH_E8=1 only). */
static int s_patch_e8 = 0;
static int s_bs_e8_patched = 0;
static unsigned long long s_bs_e8_advance = 0ull, s_bs_e8_stub = 0ull, s_bs_e8_total = 0ull;

/* R33: single-knob movie-object / slot-+0xe8 census (BS_MENUPROBE=<tick>).
 * Task 2 extends the same knob with the [mv#] lifecycle events below. */
static int s_menupro = 0;
static unsigned long long s_menupro_tick = 300ull;

/* Task P6: BS_OPENMAP=<map> + BS_OPENMAP_TICK=<n> (default 300). One FString
 * patch at 0x1cee370 (+ its one-time init byte at 0x1cee380) and one call to
 * the game's own menu travel dispatcher 0x111f62a. Silent when unset. */
static int s_openmap_on = 0;
static unsigned long long s_openmap_tick = 300ull;
static char s_openmap_name[64];

/* Task 11: BS_LOADMAP=<map> + BS_LOADMAP_TICK=<n> (default 200). One direct
 * call to UGameEngine::LoadMap 0x00b07448 with a disassembly-derived FURL.
 * The engine this-pointer is captured at UGameEngine::Tick 0x00b0f6ee. */
static int s_loadmap_on = 0;
static unsigned long long s_loadmap_tick = 200ull;
static char s_loadmap_name[64];
static volatile uint32_t s_lm_engine = 0u;
static volatile uint64_t s_lm_follow_tick = 0ull;

/* Task 12: BS_BROWSE=<map> + BS_BROWSE_TICK=<n> (default 200). Browse is the
 * engine's asynchronous travel request: it creates UNetPendingLevel* at
 * UGameEngine+0x300, which Tick later feeds to LoadMap in its own context. */
static int s_browse_on = 0;
static unsigned long long s_browse_tick = 200ull;
static char s_browse_name[64];
static char s_browse_protocol[64];
static char s_browse_host[64];
static int s_browse_valid = 1;
static volatile uint64_t s_br_call_tick = 0ull;
static volatile int s_br_later_n = 0;
/* Darwin declares pthread_main_np only under _DARWIN_C_SOURCE in some builds;
 * recomp_runtime.c uses the same local extern. Same runtime predicate as
 * thunk_bridge.c's [sem] first-wait thread=... main=... line. */
extern int pthread_main_np(void);
static int gw2_map_name(uint32_t world, char* out, size_t cap,
                        uint32_t* idx_out, uint32_t* entry_out);

/* Task 4x: BS_KEYINJECT=<tick>. One-shot Carbon key-event injection at
 * FEngineLoop::Tick through thunk_bridge's working SendEventToEventTarget path.
 * The knob lives here; the event table stays private to thunk_bridge.c. */
static int s_keyinject_on = 0;
static uint64_t s_keyinject_tick = 0ull;
static void sample_keyinject(X86Cpu* cpu, uint32_t target_vma);
extern uint32_t bs_keyinject_fire(uint32_t ev_class, uint32_t ev_kind, uint32_t keycode);

/* BS_FPS=1 (exact string): wall-clock swap telemetry. Unset leaves the hot path alone. */
static int s_fps_on = 0;
static double s_slowf_threshold_ms = 500.0;  /* BS_SLOW_FRAME_MS, default 500 */
static void sample_fps(X86Cpu* cpu, uint32_t target_vma);
static void bs_fps_install_alarm(void);

/* Task P9: BS_WORLD=1 (exact string) counts four begin-play proxy entries.
 * Unset: no hook work, no SIGALRM handler, no output. */
static int s_world_on = 0;
static void bs_world_install_alarm(void);

/* Task P10: BS_ASYNC=1 (exact string) counts six map-load async stage entries.
 * Unset: no hook work, no SIGALRM handler, no output. */
static int s_async_on = 0;
static void bs_async_install_alarm(void);

/* P11: BS_LOADFAIL=1 (exact string) counts LoadPackage-catch entries 0x0080feae,
 * the ResetLoaders call 0x008135d2 that catch invokes, and CreateLoader 0x0082c5f2
 * per 60-tick window. Unset leaves the hot path and SIGALRM untouched. */
static int s_loadfail_on = 0;
static void bs_loadfail_install_alarm(void);

/* Task 5: BS_TICKTRACE=1 exactly. BS_TICKTRACE_TICK=<n> (read only under the
 * gate, default 200) selects the traced tick. Traces that tick's direct x86_call
 * targets, counts the four UGameEngine::Tick early-arm callees, and detects the
 * vtable-indirect world/viewport call sites by their pushed return addresses.
 * Also audits zero/error-return candidates from bridged thunks in ticks 0-200.
 * Unset/other values leave the hot path, SIGALRM chain and all output untouched. */
static int s_ticktrace_on = 0;
static unsigned long long s_ticktrace_tick = 200ull;
static void bs_thz_install_alarm(void);

/* Task 7: BS_GATE=1 exactly (BS_GATE_TICKS=<comma list>, default 10,200,400,
 * read only under the gate) measures FUN_00b0c936 and WorldContext+0x3a7. */
static int s_gate_on = 0;
#define BS_GATE_TICKS_MAX 4
#define BS_GATE_LOG 8
static unsigned int s_gate_tick[BS_GATE_TICKS_MAX];
static int s_gate_tick_n = 0;
static volatile unsigned long long s_gate_calls = 0ull;
static volatile unsigned long long s_gate_ret1 = 0ull;
static volatile unsigned long long s_gate_ret0 = 0ull;
static volatile unsigned long long s_gate_tick_first = 0ull;
static volatile unsigned long long s_gate_tick_last = 0ull;
static __thread uint32_t s_gate_pending = 0u;
static __thread uint32_t s_gate_pending_esp = 0u;
static __thread unsigned long long s_gate_pending_tick = 0ull;

/* Task 9: BS_ENG=1 exactly. BS_ENG_TICKS=<comma list>, default 10,100,200,300,400,
 * read only under the gate. Samples the UGameEngine instance (EBX) fields and
 * the computed target of the world-tick candidate call site 0x00b0f9cf. */
static int s_eng_on = 0;
#define BS_ENG_TICKS_MAX 5
static unsigned int s_eng_tick[BS_ENG_TICKS_MAX];
static int s_eng_tick_n = 0;
static volatile unsigned long long s_wt_entries = 0ull;
static int s_eng_logged[BS_ENG_TICKS_MAX];

/* Task 16: BS_SET3A7=1 exactly. BS_SET3A7_TICK=<n> (default 120, read only
 * under the gate) writes 1 to engine+0x3a7 and measures the four direct calls
 * skipped by the 0x00b0f73a branch in UGameEngine::Tick. */
static int s_set3a7_on = 0;
static int s_f3_on = 0;
static void bs_f3_on_call(X86Cpu* cpu, uint32_t target_vma);
static void bs_f3_report(void);
static void bs_f3_install_alarm(void);
static int s_f3_alarm_installed;
static void bs_f3_install_alarm(void);
static unsigned long long s_set3a7_tick = 120ull;
static int s_set3a7_done = 0;
static unsigned long long s_g3_writes = 0ull;
#define BS_G3_SITES 5
static const uint32_t s_g3_site[BS_G3_SITES] = {
    0x00b0f755u, 0x00b0f773u, 0x00b0f786u, 0x00b0f78eu, 0x00b0ffb6u
};
static const uint32_t s_g3_ret[BS_G3_SITES] = {
    0x00b0f75au, 0x00b0f778u, 0x00b0f78bu, 0x00b0f793u, 0x00b0ffbbu
};
static volatile unsigned long long s_g3_pre[BS_G3_SITES], s_g3_post[BS_G3_SITES];
static volatile unsigned long long s_g3_pulse_hits[BS_G3_SITES];
static uint32_t s_g3_target[BS_G3_SITES];

/* Task 3 / p25: BS_FINALISE=<tick>, one call to the engine's own finalisation body.
 * Declared here because the env gate in bs_diag_init() runs long before the probe
 * body; the eng/g3 state it touches is declared above it too. */
static int s_fin_on = 0;
static unsigned long long s_fin_tick = 1ull, s_fin_done = 0ull;
static volatile unsigned long long s_fin_calls = 0ull;
static volatile int s_fin_wait = 0;
static volatile uint32_t s_fin_engine = 0u; /* engine pointer the call used, for the state line */
static char s_fin_target = 'A';           /* 'A' = 0x00f6fc20 (default), 'B' = 0x00f6fd34 */
static int s_fin_skip = 0;                /* BS_FINALISE_SKIP=1: guarded no-op arm */
static int s_fin_ticks_left = 6;           /* per-tick state line budget after the call */
static volatile unsigned long long s_fin_census[BS_G3_SITES]; /* armed by BS_FINALISE alone */

/* Task 1 (uworld-layout): BS_ULAYOUT state, declared here because the env gate in
 * bs_diag_init() runs long before the probe body. */
static int s_ul_on = 0;
static int s_ul_selftest = 0;
static unsigned long long s_se_call_tick = 60ull;
static int s_bi_arm = 0;
volatile unsigned g_at_calls, g_at_ctor;
static void at_entry(X86Cpu* cpu);
static void at_report(int tag);
static int s_ce_en = 0;
static int s_gx_en = 0;
static int s_at_en = 0;
static void gx_run(void);
static int s_ff_en = 0;
static void ff_trace(X86Cpu* cpu, const char* which);
static int s_pp_en = 0;
static void pp_run(void);
static int s_l4_en = 0;
static void l4_run(void);
static int s_mh_en = 0;
static void mh_run(void);
static int s_re2_en = 0;
static void re2_run(void);
static int s_fx_en = 0;
static void fx_run(X86Cpu* cpu);
static int s_rs_en = 0;
static void rs_run(X86Cpu* cpu);
static void rs_report(void);
static int s_sn_en = 0;
static void sn_note(X86Cpu* cpu, const char* tag);
static int s_re_en = 0;
static void re_note(X86Cpu* cpu, const char* tag);
static int s_sa_en = 0;
static void sa_entry(X86Cpu* cpu);
static int s_ac_en = 0;
static void ac_entry(X86Cpu* cpu);
static int s_e5_en = 0;
static void e5_line(int t);
static int s_gd_en = 0;
static void gd_line(int t);
static int s_av_en = 0;
static void av_report(void);
static int s_cf_en = 0;
static void cf_fix(void);
static int s_pl_en = 0;
static void pl_run(void);
static int s_pc2_en = 0;
static void pc2_census(void);
static int s_op_en = 0;
static void op_census(void);
static int s_ol_en = 0;
static void ol_run(void);
static int s_ch2_en = 0;
static void ch2_run(void);
static int s_dv_en = 0;
static void dv_entry(X86Cpu* cpu);
static void dv_frontend(void);
static int s_cc_en = 0;
static void cc_entry(X86Cpu* cpu);
static int s_f3a_en = 0;
static void f3a_line(int t);
static int s_gc_en = 0;
static void gc_line(int t);
static int s_ip_en = 0;
static int s_t3_en = 0;
static void t3_line(int t);
static int s_pz_en = 0;
static void pz_line(int t);
static int s_sq2_en = 0;
static void sq2_probe(void);
static int s_p1_en = 0;
static int s_tr_en = 0;
static void tr_probe(void);
static int s_lk_en = 0;
static void lk_census(void);
static int s_ev_en = 0;
static void ev_probe(void);
static int s_lv2_en = 0;
static void lv2_probe(void);
static int s_ar_en = 0;
static void ar_sample(unsigned long long t);
static int s_fc_en = 0;
static void fc_census(void);
static int s_kn_en = 0;
static void kn_census(void);
static int s_sq_en = 0;
static void sq_census(void);
static int s_lv_en = 0;
static void lv_check(void);
static int s_mx_en = 0;
static void mx_census(void);
void bs_scan_corrupt_fstring(void);
static void fs_entry(X86Cpu* cpu);
static int s_bi_done = 0;
static uint32_t s_bi_pc = 0, s_bi_flow = 0, s_bi_node = 0, s_bi_mgr = 0;
static int s_ui_on = 0;
static int s_um_on = 0;
static void fo_name(uint32_t obj, char* out, size_t cap);
static void ac_name(uint32_t obj, char* out, size_t cap);
static int s_one_en = 0;
static int s_vt2_en = 0;
static int s_dc_en = 0;
static int s_imo_en = 0;
static int s_pw_en = 0;
static int s_pf_en = 0;
static int s_se_en = 0;
static void se_snapshot(const char* tag);
static void pf_capture(void);
static int s_gt_en = 0;
static void gt_capture(void);
static int s_pfa_en = 0;
static int s_bz_en = 0;
static void cw_dump(const char* when);
static void bz_entry(X86Cpu* cpu, uint32_t fn, const char* nm);
static void pfa_entry(X86Cpu* cpu);
static void pw_capture(void);
static int s_ca6_en = 0;
static void ca6_entry(X86Cpu* cpu);
static void vt2_dump(void);
static int s_ui_done = 0;
static unsigned long long s_ul_tick = 1ull;
static int s_ul_done = 0;
static int s_ul_debug = 0;
static int ul_stub_mode = 0; /* BS_ULAYOUT_SELFTEST=stub: prove the test CAN fail */

/* Task 2 (uworld-layout): BS_UBEGIN state, declared here for the same reason. */
static int s_ub_on = 0;
static int s_ub_selftest = 0;
static int s_ub_stub = 0;

/* Task 2 (frontend-bringup): BS_CHAIN state, declared here for the env gate. */
static int s_ch_on = 0;
static int s_ch_verdict_done = 0;
static int s_eh_on = 0;
static int s_gfx_on = 0;
static int s_wvtick_on = 0;
static int s_vpclass_on = 0;
static int s_q_on = 0;
static int s_fo_on = 0;
static int s_pl_on = 0;
static int s_ns_on = 0;
static int s_ac_on = 0;
static void eh_emit_model(void);
static void gfx_control(void);
static void gfx_argv_probe(X86Cpu* cpu, uint32_t target_vma);
static void ch_verdict(void);

/* Task 5: BS_INPUT=<tick>, one engine-level key event (declared here because the
 * env gate in bs_diag_init runs long before the probe body). */
static int s_ik_on = 0;
static unsigned long long s_ik_tick = 200ull;
static int s_ik_done = 0;

/* Task 4b: BS_WORLDINFO=<tick,...>, bounded AWorldInfo snapshot at those ticks.
 * Fact A (PROVEN, from the engine's own reads at 0x00ae32ac..bb):
 *   world = MEM32(0x01c55b2c); count = [world+0x1b4] > 0; array = [world+0x1b0] != 0;
 *   info = [array] != 0; class = [info+0x20]; id word = (u16)[class+0xc4],
 *   width = (u16)[class+0xc6]; AWorldInfo id 6966 == the UStruct at 0x1b324e0.
 * Fact B (bBegunPlay offset/mask) is UNPROVEN and this probe does NOT guess it:
 * it only reports what the bytes do. Silent unless BS_WORLDINFO is set. */
static int s_wi_on = 0;
enum { BS_WI_SAMPLES = 8, BS_WI_SPAN = 0x100 };
static unsigned long long s_wi_ticks[BS_WI_SAMPLES];
static int s_wi_nticks = 0;
static int s_wi_taken = 0;
static uint8_t s_wi_snap[BS_WI_SAMPLES][BS_WI_SPAN];
static uint32_t s_wi_ptr[BS_WI_SAMPLES];
static int s_wi_have_ptr[BS_WI_SAMPLES];

/* Task 2b: BS_NOLIFT=1 (exact string) counts entries into the eight shallowest
 * "lifted=no" boot-graph nodes from build/p12_fidelity_report.txt. All eight are
 * import-stub VMAs that have x86_register aliases to real lifted bodies, so the
 * question is whether x86_call ever enters them. Unset leaves everything inert. */
static int s_nolift_on = 0;
static void bs_nolift_install_alarm(void);

/* BS_IND=1 exactly: log the indirect call *%eax at 0x007fb5b1 (lifted as
 * x86_shard_526.c:2875 x86_call(cpu, cpu->eax), return address 0x007fb5b3).
 * One target table (capped 8) plus two guarded global snapshots at ticks 10/200.
 * Unset: zero hook work, zero output. */
static int s_ind_on = 0;
static void bs_ind_install_alarm(void);

/* Task 5: BS_GWORLD=1 (exact string) logs the REAL GWorld cell at 0x01c55b2c.
 * Proven by disassembly: 0x00bc7364 reads that cell and passes the value as
 * the this pointer to 0x007fb700 (outer-chain walk); 0x00b342f6 in the spawn
 * state machine passes it as this to UWorld::SetCheckpointGuidForSpawnedActor.
 * The pointer cell 0x01a3d6b4 dereferenced at 0x00b0fed6/0x00b0fedb in
 * UGameEngine::Tick supplies the same value as this to 0x00b27814.
 * Every hop is arena-guarded; unset leaves the hot path untouched. */
static int s_gworld_on = 0;

/* Task 4 (lifter audit): BS_LOADPATH=1 counts the three proven lift stages
 * Browse 0x00b04b02, LoadMap 0x00b07448, URL/FURL wrapper 0x00b02678.
 * The first five entries per stage carry an eax-at-next-call return candidate,
 * and a chained SIGALRM handler prints one SUMMARY. Unset: fully inert. */
static int s_loadpath_on = 0;
static void bs_loadpath_install_alarm(void);

/* Task 4n: raw-word view of the live UXMainMenu objects and the UGFxMoviePlayer
 * wrappers captured at their constructors. Rides the SAME BS_MENUPROBE=<tick>
 * knob: no env var of its own, and completely inert when the knob is unset. */
enum { BS_MN_MAX = 8 };
static volatile uint32_t s_mn_menu_obj[BS_MN_MAX];  /* this at 0x0102023a */
static volatile uint32_t s_mn_plr_obj[BS_MN_MAX];   /* this at 0x005da89c */
static volatile unsigned long long s_mn_ctor_n = 0ull, s_mn_ctor_tick = 0ull;
static volatile int s_mn_ctor_logged = 0;
static void mv_decode_swf_name(uint32_t name_vma, char* out, size_t cap);

/* Task 4E: BS_FORCEMENU=<tick>, forced LoadSwfMovie of the candidate names.
 * BS_FORCEMENU_NAME=<Package.Object>[,...] is a comma-separated list that
 * replaces the defaults when set. Silent when the gate is unset. */
static int s_fm = 0;
static unsigned long long s_fm_tick = 0ull;
static volatile uint32_t s_fm_wrapper = 0u, s_fm_engine = 0u;
static const char* s_fm_names[8] = {
    "GFxFrontEndMovies.MainMenu_InWorld",
    "GFxFrontEndMovies.PressStartScreen_InWorld",
    "GFxFrontEndMovies.SinglePlayerMenu_InWorld"
};
static char s_fm_env[512];
static int s_fm_n = 3;

/* Task 4U: BS_STARTNAME=<Package.Object> + BS_STARTTICK=<tick>. One-shot call to
 * UGFxMoviePlayer::Start 0x005d6274 on the boot-created player already tracked in
 * s_mn_plr_obj (vt 0x01b00b98, def=0/root=0). Start's prologue reads [esp+4]=this
 * and [esp+8] as a truthy arg (it is NOT LoadSwfMovie's char* slot), so two cheap
 * variants fire at the same tick: v1 puts the arena name at [esp+8] (the requested
 * LoadSwfMovie-shaped call), v2 puts flag=1 there and the name at [esp+12].
 * Silent unless BOTH env vars are set. */
static int s_st_en = 0;
static unsigned long long s_st_tick = 0ull;
static char s_st_name[128];

/* Task 4M: BS_SWAPNAME=<Package.Object>. One pointer rewrite at the first real
 * boot LoadSwfMovie call whose name matches a known boot movie. Off and inert
 * unless the env var is set. */
static int s_swap_enabled = 0;
static char s_swap_to[128];
static volatile int s_swap_fired = 0;

/* Task 2: menu-movie lifecycle under the SAME knob (BS_MENUPROBE=<tick>,
 * a tick NUMBER, not a string gate - its existing strtoull semantics stay).
 * Event order: ctor, init, attach, start, advance, draw, swfdef. Counters are
 * atomic because x86_call runs on several guest threads and the SIGALRM
 * dumper reads them without taking a lock.
 * The menu def is CAPTURED from this run's LoadSwfMovie return, never a
 * hardcoded VMA: heap pointers differ between runs. */
enum { BS_MV_CTOR = 0, BS_MV_INIT, BS_MV_ATTACH, BS_MV_START, BS_MV_ADVANCE,
       BS_MV_DRAW, BS_MV_SWFDEF, BS_MV_EVENTS };
static const char* const s_mv_names[BS_MV_EVENTS] =
    { "ctor", "init", "attach", "start", "advance", "draw", "swfdef" };
static volatile unsigned long long s_mv_n[BS_MV_EVENTS];
static volatile unsigned long long s_mv_menu_n[BS_MV_EVENTS];
static volatile uint32_t s_mv_menu_root = 0u, s_mv_menu_max_dlcnt = 0u;
static volatile uint32_t s_mv_live_menu_def = 0u;
static volatile uint32_t s_mv_engine = 0u;
static volatile int s_mv_menu_root_seen = 0;
static volatile uint64_t s_mv_last_sec = 0ull;
static void mv_swf_return(uint32_t def);
static void lr_on_swf_return(uint32_t def);   /* Task 4A': load-request census */
static void lr_alarm_dump(unsigned long tick);
static void reg_dump(uint32_t engine);        /* Task 4F: movie-array entry census */
/* Task 4W: native screen-flow census + SwfMovie residency, same knob. */
static void sample_sf(X86Cpu* cpu, uint32_t target_vma);
static void sf_alarm_dump(void);
static void reg_swf_residency(unsigned long tick);
/* Called by thunk_bridge's LoadSwfMovie wrapper at the exact return, where
 * cpu->eax is the real def. Inert unless BS_MENUPROBE is set.
 * Task 4A' adds the request-outcome line here; the original def handoff below
 * is deliberately left unchanged. */
void bs_mv_on_swf_return(uint32_t def) {
    if (s_menupro) lr_on_swf_return(def);
    if (s_menupro && def) mv_swf_return(def);
}
static __thread char s_mv_swf_name[64];
static __thread char s_mv_lm_name[64];
static __thread uint32_t s_mv_swf_wrapper = 0u;
enum { BS_MV_SWFS = 8 };
static volatile uint32_t s_mv_swf_defs[BS_MV_SWFS];
static char s_mv_swf_names[BS_MV_SWFS][64];

/* Task 1: UnrealScript execution census (BS_PEPROBE=1).
 * Default target is the script interpreter's ProcessInternal entry 0x0080d1f0;
 * BS_PE_ADDR=0x... overrides it without a rebuild. Both are inert unless
 * BS_PEPROBE is exactly "1". */
static int s_pe_probe = 0;
static uint32_t s_pe_target = 0x0080d1f0u;
/* Insertion is cold (<= 32 pairs) but multi-threaded; the alarm dumper never
 * takes this lock (it is a signal handler). */
static pthread_mutex_t s_pe_pair_mutex = PTHREAD_MUTEX_INITIALIZER;
static void bs_pe_install_alarm(void);

__attribute__((constructor)) static void bs_diag_ctor(void) {
    const char* diag = getenv("BS_DIAG");
    if ((diag && *diag) || getenv("BS_ASYNC_LOG")) { bs_diag_on = 1; s_async_log = 1; }
    /* P3: enable only the force-close group; s_async_log stays 0 so no other
     * probe emits lines. Env unset leaves the hot path exactly as before. */
    const char* force = getenv("BS_FORCE_CLOSE_TICK");
    if (force && *force) {
        s_force_close_tick = strtoull(force, NULL, 10);
        if (s_force_close_tick) { s_force_enabled = 1; bs_diag_on = 1; }
    }
    /* P3 UI-construction probe only: s_async_log stays 0, so no other group emits. */
    const char* ui = getenv("BS_UI_PROBE");
    if (ui && *ui) { s_ui_probe = 1; bs_diag_on = 1; }
    /* Same gate as thunk_bridge.c's importer-frame catch: entry-side correlations only. */
    const char* cfg = getenv("BS_CONFIG_TOLERANT");
    if (cfg && cfg[0] == '1') { s_config_probe = 1; bs_diag_on = 1; }
    /* P4: GFx movie-player lifecycle gate. No other probe group emits. */
    const char* gfx_life = getenv("BS_GFX_PROBE");
    if (gfx_life && gfx_life[0] == '1') { s_gfx_life_probe = 1; bs_diag_on = 1; }
    /* P4: GFx-range census gate. No other probe group emits. */
    const char* gfx_range = getenv("BS_GFX_RANGE");
    if (gfx_range && gfx_range[0] == '1') { s_gfx_range = 1; bs_diag_on = 1; }
    /* P4: one-shot UI-activation notify injection; no other probe group emits. */
    const char* notify = getenv("BS_NOTIFY_TICK");
    if (notify && *notify) {
        uint64_t notify_tick = strtoull(notify, NULL, 10);
        if (notify_tick) { s_notify_tick = notify_tick; s_notify_enabled = 1; bs_diag_on = 1; }
    }
    /* P4 draw gate: object-field census at the movie +0xe8 no-op and at the
     * FGFxEngine::Tick entry that owns the Draw call. No other group emits. */
    const char* drawgate = getenv("BS_DRAWGATE");
    if (drawgate && drawgate[0] == '1') { s_drawgate = 1; bs_diag_on = 1; }
    /* P5: one-shot movie +0x44 poke at the +0xe8 no-op (BS_FORCE_DRAW=1). */
    const char* force_draw = getenv("BS_FORCE_DRAW");
    if (force_draw && force_draw[0] == '1') { s_force_draw = 1; bs_diag_on = 1; }
    /* P5 v2: poke the two movie-object arrays held on FGFxEngine::Tick's a0. */
    const char* force_draw2 = getenv("BS_FORCE_DRAW2");
    if (force_draw2 && force_draw2[0] == '1') { s_force_draw2 = 1; bs_diag_on = 1; }
    /* P6: movie-registration chain + FGFxEngine movie-object arrays. No other group emits. */
    const char* moviereg = getenv("BS_MOVIEREG");
    if (moviereg && moviereg[0] == '1') { s_moviereg = 1; bs_diag_on = 1; }
    /* P6 draw-call probe: log the first 12 indirect calls returning into the
     * FGFxEngine movie Draw gate. No other probe group emits. */
    const char* drawcall = getenv("BS_DRAWCALL");
    if (drawcall && drawcall[0] == '1') { s_drawcall = 1; bs_diag_on = 1; }
    /* P6 draw-flag probe: 0x0072b2e2 reads [a0+0x2460] & 0x100000 as a
     * visible/enabled gate. BS_DRAWFLAG=1 logs it; BS_FORCE_VISIBLE=1 pokes
     * that bit once when it is clear. No other probe group emits. */
    const char* drawflag = getenv("BS_DRAWFLAG");
    if (drawflag && drawflag[0] == '1') { s_drawflag = 1; bs_diag_on = 1; }
    const char* force_visible = getenv("BS_FORCE_VISIBLE");
    if (force_visible && force_visible[0] == '1') { s_force_visible = 1; bs_diag_on = 1; }
    /* P7 render-chain probe: Scaleform->UE3 geometry targets. No other group emits. */
    const char* render_probe = getenv("BS_RENDER_PROBE");
    if (render_probe && render_probe[0] == '1') { s_render_probe = 1; bs_diag_on = 1; }
    /* P9: GL draw-stub caller census (BS_GLWHO=1). No other probe group emits. */
    const char* glwho = getenv("BS_GLWHO");
    if (glwho && glwho[0] == '1') { s_glwho = 1; bs_diag_on = 1; }
    /* P11: Scaleform display-list population census + vtable-slot snapshot.
     * No other probe group emits when only BS_DISPLIST is set. */
    const char* displist = getenv("BS_DISPLIST");
    if (displist && displist[0] == '1') { s_displist = 1; bs_diag_on = 1; }
    /* Task 2 (frontend-bringup): BS_CHAIN=1. Silent unset. */
    {
        const char* ch_env = getenv("BS_CHAIN");
        if (ch_env && strcmp(ch_env, "1") == 0) { s_ch_on = 1; bs_diag_on = 1; }
        const char* s2v = getenv("BS_SEQ2");
        if (s2v && s2v[0] == '1') { s_sq2_en = 1; }
        const char* trv = getenv("BS_TREE");
        if (trv && trv[0] == '1') { s_tr_en = 1; }
        const char* lkv = getenv("BS_LINKS");
        if (lkv && lkv[0] == '1') { s_lk_en = 1; }
        const char* evv = getenv("BS_EVENT");
        if (evv && evv[0] == '1') { s_ev_en = 1; }
        const char* lv2 = getenv("BS_LEVELSEQ");
        if (lv2 && lv2[0] == '1') { s_lv2_en = 1; }
        const char* arv = getenv("BS_ARRAYS");
        if (arv && arv[0] == '1') { s_ar_en = 1; }
        const char* fcv = getenv("BS_FLOWC");
        if (fcv && fcv[0] == '1') { s_fc_en = 1; }
        const char* kn = getenv("BS_KNODE");
        if (kn && kn[0] == '1') { s_kn_en = 1; }
        const char* sq = getenv("BS_SEQ");
        if (sq && sq[0] == '1') { s_sq_en = 1; }
        const char* lv = getenv("BS_LEVEL");
        if (lv && lv[0] == '1') { s_lv_en = 1; }
        const char* mx = getenv("BS_MX");
        if (mx && mx[0] == '1') { s_mx_en = 1; }
        const char* bi = getenv("BS_BISECT");
        if (bi && bi[0]) { s_bi_arm = (int)strtol(bi, NULL, 0); bs_diag_on = 1; }
        const char* se_env = getenv("BS_SE");
        if (se_env && se_env[0] == '1') { s_se_en = 1; bs_diag_on = 1; }
        { const char* ct = getenv("BS_SE_TICK"); if (ct && ct[0]) s_se_call_tick = strtoull(ct, NULL, 0); }
        const char* pf_env = getenv("BS_PF");
        if (pf_env && pf_env[0] == '1') { s_pf_en = 1; bs_diag_on = 1; }
        const char* gt_env = getenv("BS_GATE");
        if (gt_env && gt_env[0] == '1') { s_gt_en = 1; bs_diag_on = 1; }
        { extern void bs_watch_init(void); bs_watch_init(); }
        const char* bz_env = getenv("BS_BIAS");
        if (bz_env && bz_env[0] == '1') { s_bz_en = 1; bs_diag_on = 1; }
        const char* pfa_env = getenv("BS_PFA");
        if (pfa_env && pfa_env[0] == '1') { s_pfa_en = 1; bs_diag_on = 1; }
        const char* pw_env = getenv("BS_PW");
        if (pw_env && pw_env[0] == '1') { s_pw_en = 1; bs_diag_on = 1; }
        const char* ca6_env = getenv("BS_CA6");
        if (ca6_env && ca6_env[0] == '1') { s_ca6_en = 1; bs_diag_on = 1; }
        const char* imo_env = getenv("BS_IMF");
        if (imo_env && imo_env[0] == '1') { s_imo_en = 1; bs_diag_on = 1; }
        const char* dc_env = getenv("BS_DATACMP");
        if (dc_env && dc_env[0] == '1') { s_dc_en = 1; bs_diag_on = 1; }
        const char* vt2_env = getenv("BS_VT2");
        if (vt2_env && vt2_env[0] == '1') { s_vt2_en = 1; bs_diag_on = 1; }
        const char* one_env = getenv("BS_ONESHOT");
        if (one_env && one_env[0] == '1') { s_one_en = 1; bs_diag_on = 1; }
        const char* um_env = getenv("BS_MGR1920");
        if (um_env && um_env[0] == '1') { s_um_on = 1; bs_diag_on = 1; }
        const char* ui_env = getenv("BS_UILOOKUP");
        if (ui_env && ui_env[0] == '1') { s_ui_on = 1; bs_diag_on = 1; }
        const char* ns_env = getenv("BS_NULLSITE");
        if (ns_env && ns_env[0] == '1') { s_ns_on = 1; bs_diag_on = 1; }
        const char* pl_env = getenv("BS_PLAYFLOW");
        if (pl_env && pl_env[0] == '1') { s_pl_on = 1; bs_diag_on = 1; }
        const char* at2_env = getenv("BS_AT");
        if (at2_env && at2_env[0] == '1') { s_at_en = 1; }
        const char* gx2_env = getenv("BS_GX");
        if (gx2_env && gx2_env[0] == '1') { s_gx_en = 1; }
        const char* ce2_env = getenv("BS_CE");
        if (ce2_env && ce2_env[0] == '1') { s_ce_en = 1; }
        const char* ff2_env = getenv("BS_FF");
        if (ff2_env && ff2_env[0] == '1') { s_ff_en = 1; }
        const char* pp2_env = getenv("BS_PP");
        if (pp2_env && pp2_env[0] == '1') { s_pp_en = 1; }
        const char* l42_env = getenv("BS_L4");
        if (l42_env && l42_env[0] == '1') { s_l4_en = 1; }
        const char* mh2_env = getenv("BS_MH");
        if (mh2_env && mh2_env[0] == '1') { s_mh_en = 1; }
        const char* re3_env = getenv("BS_RE2");
        if (re3_env && re3_env[0] == '1') { s_re2_en = 1; }
        const char* fx2_env = getenv("BS_FIRE");
        if (fx2_env && fx2_env[0] == '1') { s_fx_en = 1; }
        const char* rs2_env = getenv("BS_RESEND");
        if (rs2_env && rs2_env[0] == '1') { s_rs_en = 1; }
        const char* sn2_env = getenv("BS_SN");
        if (sn2_env && sn2_env[0] == '1') { s_sn_en = 1; }
        const char* re2_env = getenv("BS_RE");
        if (re2_env && re2_env[0] == '1') { s_re_en = 1; }
        const char* sa2_env = getenv("BS_SA");
        if (sa2_env && sa2_env[0] == '1') { s_sa_en = 1; }
        const char* ac2_env = getenv("BS_AC");
        if (ac2_env && ac2_env[0] == '1') { s_ac_en = 1; }
        const char* e5_env = getenv("BS_E5");
        if (e5_env && e5_env[0] == '1') { s_e5_en = 1; }
        const char* gd_env = getenv("BS_GD");
        if (gd_env && gd_env[0] == '1') { s_gd_en = 1; }
        const char* av_env = getenv("BS_AV");
        if (av_env && av_env[0] == '1') { s_av_en = 1; }
        const char* cf_env = getenv("BS_CDOFIX");
        if (cf_env && cf_env[0] == '1') { s_cf_en = 1; }
        const char* pl2_env = getenv("BS_PL");
        if (pl2_env && pl2_env[0] == '1') { s_pl_en = 1; }
        const char* pc2_env = getenv("BS_PC2");
        if (pc2_env && pc2_env[0] == '1') { s_pc2_en = 1; }
        const char* op_env = getenv("BS_OP");
        if (op_env && op_env[0] == '1') { s_op_en = 1; }
        const char* ol_env = getenv("BS_OL");
        if (ol_env && ol_env[0] == '1') { s_ol_en = 1; }
        const char* ch2_env = getenv("BS_CH2");
        if (ch2_env && ch2_env[0] == '1') { s_ch2_en = 1; }
        const char* dv_env = getenv("BS_DV");
        if (dv_env && dv_env[0] == '1') { s_dv_en = 1; }
        const char* cc_env = getenv("BS_CC");
        if (cc_env && cc_env[0] == '1') { s_cc_en = 1; }
        const char* f3_env = getenv("BS_F3A");
        if (f3_env && f3_env[0] == '1') { s_f3a_en = 1; }
        const char* gc_env = getenv("BS_GC");
        if (gc_env && gc_env[0] == '1') { s_gc_en = 1; }
        const char* ip_env = getenv("BS_IP");
        if (ip_env && ip_env[0] == '1') { s_ip_en = 1; }
        const char* t3_env = getenv("BS_T3");
        if (t3_env && t3_env[0] == '1') { s_t3_en = 1; }
        const char* pz_env = getenv("BS_PZ");
        if (pz_env && pz_env[0] == '1') { s_pz_en = 1; }
        const char* p1_env = getenv("BS_P1");
        if (p1_env && p1_env[0] == '1') { s_p1_en = 1; bs_diag_on = 1; }
        const char* fo_env = getenv("BS_FLOWOBJ");
        if (fo_env && fo_env[0] == '1') { s_fo_on = 1; bs_diag_on = 1; }
        const char* ac_env = getenv("BS_ACTORS");
        if (ac_env && ac_env[0] == '1') { s_ac_on = 1; bs_diag_on = 1; }
        const char* q_env = getenv("BS_QUEUE");
        if (q_env && q_env[0] == '1') { s_q_on = 1; bs_diag_on = 1; }
        const char* vp_env = getenv("BS_VPCLASS");
        if (vp_env && vp_env[0] == '1') { s_vpclass_on = 1; bs_diag_on = 1; }
        const char* wvtick_env = getenv("BS_WVTICK");
        if (wvtick_env && wvtick_env[0] == '1') { s_wvtick_on = 1; bs_diag_on = 1; }
        const char* gfx_env = getenv("BS_GFX");
        if (gfx_env && strcmp(gfx_env, "1") == 0) { s_gfx_on = 1; bs_diag_on = 1; }
        const char* eh_env = getenv("BS_EH");
        if (eh_env && strcmp(eh_env, "1") == 0) { s_eh_on = 1; bs_diag_on = 1; }
    }
    /* P14: movie-def root/display-list numbers, gated by BS_MOVIEDEF=1. */
    const char* moviedef = getenv("BS_MOVIEDEF");
    if (moviedef && moviedef[0] == '1') { s_moviedef = 1; bs_diag_on = 1; }
    const char* gotoframe = getenv("BS_GOTOFRAME");
    if (gotoframe && gotoframe[0] == '1') { s_gotoframe = 1; bs_diag_on = 1; }
    /* P16: per-target x86_call census, gated by BS_DLISTPOP=1 only. */
    const char* dlistpop = getenv("BS_DLISTPOP");
    if (dlistpop && dlistpop[0] == '1') { s_dlistpop = 1; bs_diag_on = 1; }
    /* P17: per-frame display-walk census, gated by BS_DISPLAYWALK=1 only. */
    const char* displaywalk = getenv("BS_DISPLAYWALK");
    if (displaywalk && displaywalk[0] == '1') { s_displaywalk = 1; bs_diag_on = 1; }
    /* P18: display-list character/vtable census, gated by BS_DLCLASS=1 only. */
    const char* dlclass = getenv("BS_DLCLASS");
    if (dlclass && dlclass[0] == '1') { s_dlclass = 1; bs_diag_on = 1; }
    /* P18b: live viewport-vtable heap scan, gated by BS_VPVT=1 only. */
    const char* vpvt = getenv("BS_VPVT");
    if (vpvt && vpvt[0] == '1') { s_vpvt = 1; bs_diag_on = 1; }
    /* P19: live UXMainMenu object census, gated by BS_MENUOBJ=1 only. */
    const char* menuobj = getenv("BS_MENUOBJ");
    if (menuobj && menuobj[0] == '1') { s_menuobj = 1; bs_diag_on = 1; }
    /* P19-e8: patch the movie-player vtable +0xe8 slots after tick 5. */
    const char* patch_e8 = getenv("BS_PATCH_E8");
    if (patch_e8 && patch_e8[0] == '1') { s_patch_e8 = 1; bs_diag_on = 1; }
    /* R33: one knob for the live movie-object walk and the per-vtable +0xe8
     * dispatch census. Value selects the dump tick (default 300). */
    const char* menupro = getenv("BS_MENUPROBE");
    if (menupro && *menupro) {
        unsigned long long t = strtoull(menupro, NULL, 10);
        s_menupro_tick = t ? t : 300ull;
        s_menupro = 1; bs_diag_on = 1;
    }
    /* Task P6: one-shot map open. Both the map and (optionally) the tick come
     * from the environment; BS_OPENMAP unset leaves the hot path untouched. */
    const char* openmap = getenv("BS_OPENMAP");
    if (openmap && *openmap) {
        const char* openmap_tick = getenv("BS_OPENMAP_TICK");
        unsigned long long t = (openmap_tick && *openmap_tick)
                             ? strtoull(openmap_tick, NULL, 10) : 0ull;
        snprintf(s_openmap_name, sizeof(s_openmap_name), "%s", openmap);
        s_openmap_tick = t ? t : 300ull;
        s_openmap_on = 1; bs_diag_on = 1;
    }
    /* Task 11: direct LoadMap; unset leaves the hot path untouched. */
    const char* loadmap = getenv("BS_LOADMAP");
    if (loadmap && *loadmap) {
        const char* loadmap_tick = getenv("BS_LOADMAP_TICK");
        unsigned long long t = (loadmap_tick && *loadmap_tick)
                             ? strtoull(loadmap_tick, NULL, 10) : 0ull;
        snprintf(s_loadmap_name, sizeof(s_loadmap_name), "%s", loadmap);
        s_loadmap_tick = t ? t : 200ull;
        s_loadmap_on = 1; bs_diag_on = 1;
    }
    /* Task 12: Browse travel request; unset leaves the hot path untouched. */
    const char* browse = getenv("BS_BROWSE");
    if (browse && *browse) {
        const char* browse_tick = getenv("BS_BROWSE_TICK");
        unsigned long long t = (browse_tick && *browse_tick)
                             ? strtoull(browse_tick, NULL, 10) : 0ull;
        snprintf(s_browse_name, sizeof(s_browse_name), "%s", browse);
        s_browse_tick = t ? t : 200ull;
        s_browse_on = 1; bs_diag_on = 1;
    }
    /* Task 13: URL validity knobs, read only under the BS_BROWSE gate. */
    const char* browse_protocol = getenv("BS_BROWSE_PROTOCOL");
    snprintf(s_browse_protocol, sizeof(s_browse_protocol), "%s",
             (browse_protocol && *browse_protocol) ? browse_protocol : "unreal");
    const char* browse_host = getenv("BS_BROWSE_HOST");
    snprintf(s_browse_host, sizeof(s_browse_host), "%s",
             (browse_host && *browse_host) ? browse_host : "L");
    const char* browse_valid = getenv("BS_BROWSE_VALID");
    if (browse_valid && *browse_valid) {
        const long v = strtol(browse_valid, NULL, 10);
        s_browse_valid = (v == 0L) ? 0 : 1;
    }
    /* Task 4x: unset leaves the hot path untouched. */
    const char* keyinject = getenv("BS_KEYINJECT");
    if (keyinject && *keyinject) {
        uint64_t t = strtoull(keyinject, NULL, 10);
        if (t) { s_keyinject_tick = t; s_keyinject_on = 1; bs_diag_on = 1; }
    }
    /* Task 4U: Start-with-name; both env vars are required, unset stays silent. */
    const char* st_name = getenv("BS_STARTNAME");
    const char* st_tick_env = getenv("BS_STARTTICK");
    if (st_name && *st_name && st_tick_env && *st_tick_env) {
        unsigned long long t = strtoull(st_tick_env, NULL, 10);
        if (t) {
            snprintf(s_st_name, sizeof(s_st_name), "%s", st_name);
            s_st_tick = t; s_st_en = 1; bs_diag_on = 1;
        }
    }
    /* Task 4E: one-shot forced menu-name load; value is the tick number.
     * BS_FORCEMENU_NAME is read only under this gate, so unset stays silent. */
    const char* forcemenu = getenv("BS_FORCEMENU");
    if (forcemenu && *forcemenu) {
        unsigned long long t = strtoull(forcemenu, NULL, 10);
        if (t) {
            const char* forcemenu_name = getenv("BS_FORCEMENU_NAME");
            if (forcemenu_name && *forcemenu_name) {
                snprintf(s_fm_env, sizeof(s_fm_env), "%s", forcemenu_name);
                s_fm_n = 0;
                for (char* tok = strtok(s_fm_env, ","); tok && s_fm_n < 8; tok = strtok(NULL, ","))
                    s_fm_names[s_fm_n++] = tok;
            }
            s_fm_tick = t; s_fm = 1; bs_diag_on = 1;
        }
    }
    /* Task 4M: one name-pointer rewrite; unset leaves this group silent. */
    const char* swapname = getenv("BS_SWAPNAME");
    if (swapname && *swapname) {
        snprintf(s_swap_to, sizeof(s_swap_to), "%s", swapname);
        s_swap_enabled = 1; bs_diag_on = 1;
    }
    /* Task 1: script-VM dispatch census. BS_PE_ADDR changes only this group's
     * target VMA; BS_PEPROBE stays the sole gate, so an unset env is silent. */
    const char* peprobe = getenv("BS_PEPROBE");
    if (peprobe && strcmp(peprobe, "1") == 0) {
        const char* pe_addr = getenv("BS_PE_ADDR");
        if (pe_addr && *pe_addr) {
            unsigned long long parsed = strtoull(pe_addr, NULL, 0);
            if (parsed && parsed <= 0xffffffffull) s_pe_target = (uint32_t)parsed;
        }
        s_pe_probe = 1; bs_diag_on = 1;
        /* Install before main() replaces SIGALRM; bs_pe_ensure_alarm() below
         * re-installs once after the runner has installed its own handler. */
        bs_pe_install_alarm();
    }
    /* BS_FPS=1 exactly: wall-clock frame telemetry, silent when unset/other. */
    const char* fps_env = getenv("BS_FPS");
    if (fps_env && strcmp(fps_env, "1") == 0) {
        s_fps_on = 1; bs_diag_on = 1;
        const char* slowf = getenv("BS_SLOW_FRAME_MS");
        if (slowf && *slowf) {
            const double v = strtod(slowf, NULL);
            if (v > 0.0) s_slowf_threshold_ms = v;
        }
        /* Install before main() replaces SIGALRM; the first guest call re-installs. */
        bs_fps_install_alarm();
    }
    /* BS_WORLD=1 exactly: begin-play proxy census. Unset leaves everything inert. */
    const char* world_env = getenv("BS_WORLD");
    if (world_env && strcmp(world_env, "1") == 0) {
        s_world_on = 1; bs_diag_on = 1;
        bs_world_install_alarm();
    }
    /* BS_ASYNC=1 exactly: async map-load stage census. Unset leaves everything inert. */
    const char* async_env = getenv("BS_ASYNC");
    if (async_env && strcmp(async_env, "1") == 0) {
        s_async_on = 1; bs_diag_on = 1;
        bs_async_install_alarm();
    }
    /* BS_LOADFAIL=1 exactly: load-discard census. Unset leaves everything inert. */
    const char* loadfail_env = getenv("BS_LOADFAIL");
    if (loadfail_env && strcmp(loadfail_env, "1") == 0) {
        s_loadfail_on = 1; bs_diag_on = 1;
        bs_loadfail_install_alarm();
    }
    /* BS_NOLIFT=1 exactly: no-lift stub-alias entry census. Silent when unset. */
    const char* nolift_env = getenv("BS_NOLIFT");
    if (nolift_env && strcmp(nolift_env, "1") == 0) {
        s_nolift_on = 1; bs_diag_on = 1;
        bs_nolift_install_alarm();
    }
    /* BS_IND=1 exactly: indirect-dispatch target + guarded GWorld census. Silent unset. */
    const char* ind_env = getenv("BS_IND");
    if (ind_env && strcmp(ind_env, "1") == 0) {
        s_ind_on = 1; bs_diag_on = 1;
        bs_ind_install_alarm();
    }
    /* BS_GWORLD=1 exactly: three guarded snapshots of the real GWorld cell.
     * Unset leaves the hot path, SIGALRM and all output untouched. */
    const char* gworld_env = getenv("BS_GWORLD");
    if (gworld_env && strcmp(gworld_env, "1") == 0) {
        s_gworld_on = 1; bs_diag_on = 1;
    }
    /* BS_LOADPATH=1 exactly: three-stage load census. Silent unset. */
    const char* loadpath_env = getenv("BS_LOADPATH");
    if (loadpath_env && strcmp(loadpath_env, "1") == 0) {
        s_loadpath_on = 1; bs_diag_on = 1;
        bs_loadpath_install_alarm();
    }
    /* BS_TICKTRACE=1 exactly: one-tick direct-callee census plus the
     * boot-phase thunk zero/error-return audit. BS_TICKTRACE_TICK=<n> optionally
     * selects the tick (default 200) and is read ONLY under this gate. Any
     * other BS_TICKTRACE value (e.g. "yes") leaves everything inert. */
    const char* ticktrace_env = getenv("BS_TICKTRACE");
    if (ticktrace_env && strcmp(ticktrace_env, "1") == 0) {
        const char* ticktrace_tick_env = getenv("BS_TICKTRACE_TICK");
        unsigned long long t = (ticktrace_tick_env && *ticktrace_tick_env)
                             ? strtoull(ticktrace_tick_env, NULL, 10) : 0ull;
        s_ticktrace_tick = t ? t : 200ull;
        s_ticktrace_on = 1; bs_diag_on = 1;
        bs_thz_install_alarm();
    }
    /* BS_GATE=1 exactly: FUN_00b0c936 and WorldContext+0x3a7 census. */
    const char* gate_env = getenv("BS_GATE");
    if (gate_env && strcmp(gate_env, "1") == 0) {
        const char* gate_ticks_env = getenv("BS_GATE_TICKS");
        char gate_ticks_buf[128];
        snprintf(gate_ticks_buf, sizeof(gate_ticks_buf), "%s",
                 (gate_ticks_env && *gate_ticks_env) ? gate_ticks_env : "10,200,400");
        for (char* tok = strtok(gate_ticks_buf, ","); tok && s_gate_tick_n < BS_GATE_TICKS_MAX;
             tok = strtok(NULL, ",")) {
            unsigned int v = (unsigned int)strtoul(tok, NULL, 10);
            if (!v) continue;
            int dup = 0;
            for (int i = 0; i < s_gate_tick_n; ++i)
                if (s_gate_tick[i] == v) { dup = 1; break; }
            if (!dup) s_gate_tick[s_gate_tick_n++] = v;
        }
        if (!s_gate_tick_n) s_gate_tick[s_gate_tick_n++] = 10u;
        s_gate_on = 1; bs_diag_on = 1;
        bs_thz_install_alarm();
    }
    /* BS_ENG=1 exactly: engine-field + world-tick-site census. */
    const char* eng_env = getenv("BS_ENG");
    if (eng_env && strcmp(eng_env, "1") == 0) {
        const char* eng_ticks_env = getenv("BS_ENG_TICKS");
        char eng_ticks_buf[128];
        snprintf(eng_ticks_buf, sizeof(eng_ticks_buf), "%s",
                 (eng_ticks_env && *eng_ticks_env) ? eng_ticks_env : "10,100,200,300,400");
        for (char* tok = strtok(eng_ticks_buf, ","); tok && s_eng_tick_n < BS_ENG_TICKS_MAX;
             tok = strtok(NULL, ",")) {
            unsigned int v = (unsigned int)strtoul(tok, NULL, 10);
            if (!v) continue;
            int dup = 0;
            for (int i = 0; i < s_eng_tick_n; ++i)
                if (s_eng_tick[i] == v) { dup = 1; break; }
            if (!dup) s_eng_tick[s_eng_tick_n++] = v;
        }
        if (!s_eng_tick_n) s_eng_tick[s_eng_tick_n++] = 10u;
        s_eng_on = 1; bs_diag_on = 1;
        bs_thz_install_alarm();
    }
    /* BS_SET3A7=1 exactly: one-byte engine flag set + four-call census. */
    const char* set3a7_env = getenv("BS_SET3A7");
    if (set3a7_env && strcmp(set3a7_env, "1") == 0) {
        const char* set3a7_tick_env = getenv("BS_SET3A7_TICK");
        unsigned long long t = (set3a7_tick_env && *set3a7_tick_env)
                             ? strtoull(set3a7_tick_env, NULL, 10) : 0ull;
        s_set3a7_tick = t ? t : 120ull;
        s_set3a7_on = 1; bs_diag_on = 1;
        bs_thz_install_alarm();
    }
    /* Task 3: BS_FINALISE=1 exactly (+ BS_FINALISE_TICK, default 1). One call to the
     * engine's own finalisation body; silent unless the gate is set. Independent of
     * BS_SET3A7 -- enabling one must never arm the other. */
    {
        const char* fin_env = getenv("BS_FINALISE");
        if (fin_env && strcmp(fin_env, "1") == 0) {
            const char* fin_tick_env = getenv("BS_FINALISE_TICK");
            unsigned long long ft = (fin_tick_env && *fin_tick_env)
                                  ? strtoull(fin_tick_env, NULL, 10) : 0ull;
            s_fin_tick = ft ? ft : 1ull;
            const char* tgt = getenv("BS_FINALISE_TARGET");
            if (tgt && (tgt[0] == 'B' || tgt[0] == 'b')) s_fin_target = 'B';
            const char* skip = getenv("BS_FINALISE_SKIP");
            if (skip && strcmp(skip, "1") == 0) s_fin_skip = 1;
            s_fin_on = 1; bs_diag_on = 1;
            bs_thz_install_alarm();
        }
    }
    /* Step 2: BS_FLA3A7=1 exactly. READ-ONLY census of the four finalisation
     * wrappers plus a per-tick UGameEngine+0x3a7 sample. Never writes +0x3a7,
     * never calls a guest function, and shares no state with BS_SET3A7/BS_FINALISE. */
    {
        const char* f3_env = getenv("BS_FLA3A7");
        /* NOTE: deliberately does NOT set bs_diag_on - see the group comment.
         * bs_thz_install_alarm() is still needed: it installs the handler that
         * prints the shutdown TOTALs. It arms no other group's sampling. */
        /* bs_diag_on is the DISPATCH gate: recomp_runtime.c:448 calls
         * bs_diag_on_call only when it is set ("if (bs_diag_on) bs_diag_on_call(...)").
         * Not setting it made this group unreachable. Setting it arms no other group:
         * every other group's sampling is gated on its own s_*_on flag, all of which
         * stay 0 here. With them 0 the per-call work is: one flag test and the four
         * integer compares below.
         * Do NOT install the SIGALRM handler here: main() in x86_trap.c installs
         * on_crash AFTER this constructor runs and would overwrite it (x86_trap.c:310). */
        if (f3_env && strcmp(f3_env, "1") == 0) {
            s_f3_on = 1; bs_diag_on = 1;
            fprintf(stderr, "[f3a7#] ARMED (read-only; counts 4 wrappers, never writes +0x3a7)\n");
            fflush(stderr);
        }
    }
    /* Task 4b: BS_WORLDINFO=<tick>[,<tick>...] BOUNDED AWorldInfo snapshots. The plan's
     * STOP applies: Fact B (bBegunPlay offset/mask) is unproven, so this probe only
     * reports the bytes and their diffs -- it never guesses a bit. Silent unset. */
    {
        const char* wi_env = getenv("BS_WORLDINFO");
        if (wi_env && *wi_env) {
            const char* q = wi_env;
            while (*q && s_wi_nticks < BS_WI_SAMPLES) {
                char* end = NULL;
                const unsigned long long t = strtoull(q, &end, 10);
                if (end == q) break;
                s_wi_ticks[s_wi_nticks++] = t;
                q = end;
                while (*q == ',' || *q == ' ') ++q;
            }
            if (s_wi_nticks > 0) { s_wi_on = 1; bs_diag_on = 1; }
        }
    }
    /* Task 5: BS_INPUT=<tick>, ONE engine-level key event. Silent unset. */
    {
        const char* ik_env = getenv("BS_INPUT");
        if (ik_env && *ik_env) {
            const unsigned long long t = strtoull(ik_env, NULL, 10);
            s_ik_tick = t ? t : 200ull;
            s_ik_on = 1; bs_diag_on = 1;
        }
    }
    /* Task 2 (uworld-layout): BS_UBEGIN=1 and its selftest. Silent unset. */
    {
        const char* ub_env = getenv("BS_UBEGIN");
        const char* ub_st = getenv("BS_UBEGIN_SELFTEST");
        if (ub_st && (strcmp(ub_st, "1") == 0 || strcmp(ub_st, "stub") == 0)) {
            s_ub_selftest = 1; s_ub_on = 1; bs_diag_on = 1;
            if (strcmp(ub_st, "stub") == 0) s_ub_stub = 1;   /* mislabelling stub arm */
        }
        if (ub_env && *ub_env) { s_ub_on = 1; bs_diag_on = 1; }
    }
    /* Task 1 (uworld-layout): BS_ULAYOUT=<tick> and the selftest. Silent unset. */
    {
        const char* ul_env = getenv("BS_ULAYOUT");
        const char* ul_st = getenv("BS_ULAYOUT_SELFTEST");
        if (ul_st && (strcmp(ul_st, "1") == 0 || strcmp(ul_st, "stub") == 0)) {
            s_ul_selftest = 1; s_ul_on = 1; bs_diag_on = 1;
            /* "stub" forces the predicate to reject everything: the selftest must then FAIL.
             * This is the measurement that the two-sided test can actually fail. */
            if (strcmp(ul_st, "stub") == 0) ul_stub_mode = 1;
        }
        if (ul_env && *ul_env) {
            const unsigned long long t = strtoull(ul_env, NULL, 10);
            s_ul_tick = t ? t : 1ull;
            const char* dbg = getenv("BS_ULAYOUT_DEBUG");
            if (dbg && strcmp(dbg, "1") == 0) s_ul_debug = 1;
            s_ul_on = 1; bs_diag_on = 1;
        }
    }
    /* BS_LOADUI=1 exactly: close-call census + per-60-tick viewport fields; silent unset. */
    const char* loadui_env = getenv("BS_LOADUI");
    if (loadui_env && loadui_env[0] == '1') { s_loadui = 1; bs_diag_on = 1; }
    /* P8 guest-heap probe: BS_HEAP_PROBE=1 only; enables no other diag group. */
    const char* heap_probe = getenv("BS_HEAP_PROBE");
    if (heap_probe && heap_probe[0] == '1') bs_heap_probe_on = 1;
    /* P3 clipctor: BS_CLIPCTOR=1 exactly; counts the two movie-clip ctors and records
     * each walked character's vtable and [vtable+0x78]. Silent unset. */
    {
        const char* cc_env = getenv("BS_CLIPCTOR");
        if (cc_env && strcmp(cc_env, "1") == 0) {
            s_clipctor = 1; bs_diag_on = 1;
            fprintf(stderr, "[cc#] ARMED vtable:0x01b06348 slot=+0x78 "
                            "ctors=unavailable(x86_call-only hook; ctors entered by in-function calls)\n");
            fflush(stderr);
        }
    }
    /* P8 flowprobe: BS_FLOWPROBE=1 exactly. Does anything call PlayFlow at boot? Silent unset. */
    {
        const char* fp_env = getenv("BS_FLOWPROBE");
        if (fp_env && strcmp(fp_env, "1") == 0) {
            s_flowprobe = 1; bs_diag_on = 1;
            fprintf(stderr, "[fp#] ARMED add=0x014020fe/0x01193cca handler=0x01192688 "
                            "playflow=0x0118f98a pusher=0x01193ca6\n");
            fflush(stderr);
        }
    }
    /* P10-A zeroprobe: BS_ZEROPROBE=1 exactly. Is the block zeroed before the class ctor?
     * Silent unset. */
    {
        const char* zp_env = getenv("BS_ZEROPROBE");
        if (zp_env && strcmp(zp_env, "1") == 0) {
            s_zeroprobe = 1; bs_diag_on = 1;
            fprintf(stderr, "[zp#] ARMED init_ret=0x007fb520 pre-init, whole block "
                            "[obj+0x00,obj+0x98) alloc=0x007fb511 init=0x007fb51b\n");
            fflush(stderr);
        }
    }
    /* P11 flowobj: BS_FLOWOBJ=1 exactly. The screen-flow object census (C11). Silent unset. */
    {
        const char* fo_env = getenv("BS_FLOWOBJ");
        if (fo_env && strcmp(fo_env, "1") == 0) {
            s_flowobj = 1; bs_diag_on = 1;
            fprintf(stderr, "[fo#] ARMED playmovie_ctor=0x01194d2a "
                            "base_ctor=0x01190322 (UXScreenFlow::InternalConstructor)\n");
            fflush(stderr);
        }
    }
    /* P12 Task 2 supplyflow: BS_SUPPLYFLOW=1 exactly. Implies the flow-object capture, since
     * the supply needs the addresses the census collects. Silent unset. */
    {
        const char* sf_env = getenv("BS_SUPPLYFLOW");
        if (sf_env && strcmp(sf_env, "1") == 0) {
            s_supplyflow = 1;
            s_flowobj = 1;          /* capture implied */
            bs_diag_on = 1;
            fprintf(stderr, "[sf#] ARMED playflow=0x0118f98a flowobj_capture=on "
                            "pc_chain=0x0113dea8 one_shot=1\n");
            fflush(stderr);
        }
    }
    /* P14 gameplayers: BS_GAMEPLAYERS=1 exactly. Does the transition gate's count ever leave
     * zero in a real boot? Silent unset. */
    {
        const char* gp_env = getenv("BS_GAMEPLAYERS");
        if (gp_env && strcmp(gp_env, "1") == 0) {
            s_gameplayers = 1; bs_diag_on = 1;
            fprintf(stderr, "[gp#] ARMED global=0x01a3d5a4 gate=0x00b42984 "
                            "(cmp $0x0,0x1b4(engine); jle) offsets=data:+0x1b0 "
                            "num:+0x1b4 max:+0x1b8 cadence=first5,+every300,+every change\n");
            fflush(stderr);
        }
    }
    /* P20 mgrscan: BS_MGRSCAN=1 exactly. Does the engine ever hold its own UXScreenManager, and
     * does the transition gate ever leave zero? Silent unset. */
    {
        const char* mg_env = getenv("BS_MGRSCAN");
        if (mg_env && strcmp(mg_env, "1") == 0) {
            s_mgrscan = 1; bs_diag_on = 1;
            fprintf(stderr, "[mgr#] ARMED global=0x01a3d5a4 vtbl=0x01b85f48 "
                            "checkpoints=300,1200,2400 scan_max=64MB\n");
            fflush(stderr);
        }
    }
    /* P22 handdraw: BS_HANDDRAW=1 exactly. Hand-call the character Display on live
     * characters, with the +0x78 null-renderer check the real body lacks. Silent unset. */
    {
        const char* hd_env = getenv("BS_HANDDRAW");
        if (hd_env && strcmp(hd_env, "1") == 0) {
            s_handdraw = 1; bs_diag_on = 1;
            fprintf(stderr, "[hd#] ARMED vtbl=0x1b063c0 slot0=0x6ed29c swap=1200 "
                            "max=8 scan_max=64MB\n");
            fflush(stderr);
        }
    }
    /* P26 objvp: BS_OBJVP=1 exactly. Census live characters by vptr class; no calls. */
    {
        const char* ov_env = getenv("BS_OBJVP");
        if (ov_env && strcmp(ov_env, "1") == 0) {
            s_objvp = 1; bs_diag_on = 1;
            fprintf(stderr, "[ovp#] ARMED tables=0x1b06348,0x1b07548,0x1b07708,0x1b0771c,0x1b08238 "
                            "swap=1200 first3_each heap_to_top=1\n");
            fflush(stderr);
        }
    }
    /* P28 gendraw: BS_GENDRAW=1 exactly. Call Display on live GFxGenericCharacter objects. */
    {
        const char* gd_env = getenv("BS_GENDRAW");
        if (gd_env && strcmp(gd_env, "1") == 0) {
            s_gendraw = 1; bs_diag_on = 1;
            fprintf(stderr, "[gdw#] ARMED vptr=0x1b06348 display=0x6ed29c swap=1200 "
                            "max=8 native=1\n");
            fflush(stderr);
        }
    }
    /* P33 fxgate: BS_FXGATE=1 exactly. Count the live GFx render gate. Silent unset. */
    {
        const char* fg_env = getenv("BS_FXGATE");
        if (fg_env && strcmp(fg_env, "1") == 0) {
            s_fxgate = 1; bs_diag_on = 1;
            fprintf(stderr, "[fg#] ARMED vp=0x00c08689 render=0x005c903e "
                            "dlist=0x005e7478 d65=0x005e656a\n");
            fflush(stderr);
        }
    }
    /* P34 pgate: BS_PGATE=1 exactly. Init gate, sequence tick, throw order. Silent unset. */
    {
        const char* pg_env = getenv("BS_PGATE");
        if (pg_env && strcmp(pg_env, "1") == 0) {
            s_pgate = 1; bs_diag_on = 1;
            fprintf(stderr, "[pg#] ARMED init=0x00b02678 seqtick=0x00c25642 "
                            "seqevent=0x00c25722 throw=0x01404cc6\n");
            fflush(stderr);
        }
    }
    /* P36 seqarr: BS_SEQARR=1 exactly. Census live sequence objects. Silent unset. */
    {
        const char* sa_env = getenv("BS_SEQARR");
        if (sa_env && strcmp(sa_env, "1") == 0) {
            s_seqarr = 1; bs_diag_on = 1;
            fprintf(stderr, "[sq#] ARMED evt=0x1a9f6a0 seq=0x1b34858 "
                            "swap=300,1200\n");
            fflush(stderr);
        }
    }
    /* P38 movielist: BS_MOVIELIST=1 exactly. Read FGFxEngine's real movie list. Silent unset. */
    {
        const char* ml_env = getenv("BS_MOVIELIST");
        if (ml_env && strcmp(ml_env, "1") == 0) {
            s_movielist = 1; bs_diag_on = 1;
            fprintf(stderr, "[ml#] ARMED render=0x005c903e start=0x005d6274 "
                            "adv=0x005d6a2e dlist=0x005e7478\n");
            fflush(stderr);
        }
    }
    /* P41 rhi3: BS_RHI3=1 exactly. Count the three RHI wrappers + DrawIndexedTriList. */
    {
        const char* r3_env = getenv("BS_RHI3");
        if (r3_env && strcmp(r3_env, "1") == 0) {
            s_rhi3 = 1; bs_diag_on = 1;
            /* Install at ARM time, not on first hit: a run in which no wrapper fires must
             * still print its TOTAL, or a silent zero cannot be told from a broken probe
             * (the P30 lesson). */
            r3_ensure_alarm();
            fprintf(stderr, "[r3#] ARMED a3fa6=0x000a3fa6 a40ba=0x000a40ba "
                            "a43d2=0x000a43d2 dlist=0x005e7478\n");
            fflush(stderr);
        }
    }
    /* P44 gldraw: BS_GLDRAW=1 exactly. GL state rows at draw entries and at swap. */
    {
        const char* dl_env = getenv("BS_GLDRAW");
        if (dl_env && strcmp(dl_env, "1") == 0) {
            s_gldraw = 1; bs_diag_on = 1;
            fprintf(stderr, "[dr#] ARMED fns=0xa43d2,0xa40ba,0xa3fa6,0xa4050 "
                            "rows=2_each\n");
            fflush(stderr);
        }
    }
    /* P45 vbuf: BS_VBUF=1 exactly. Deep samples of a40ba/a3fa6 with vertex data. */
    {
        const char* vb_env = getenv("BS_VBUF");
        if (vb_env && strcmp(vb_env, "1") == 0) {
            s_vbuf = 1; bs_diag_on = 1;
            fprintf(stderr, "[vb#] ARMED fns=0x000a40ba,0x000a3fa6 every=2000 rows=4\n");
            fflush(stderr);
        }
    }
    /* P46 varray: BS_VARR=1 exactly. Client-side vertex/colour arrays of a40ba. */
    {
        const char* va_env = getenv("BS_VARR");
        if (va_env && strcmp(va_env, "1") == 0) {
            s_varray = 1; bs_diag_on = 1;
            fprintf(stderr, "[va#] ARMED fn=0x000a40ba every=500 rows=4\n");
            fflush(stderr);
        }
    }
    /* P50 saveload: BS_SAVELOAD=1 exactly. Who requests the save load, and with what name. */
    {
        const char* sl_env = getenv("BS_SAVELOAD");
        if (sl_env && strcmp(sl_env, "1") == 0) {
            s_saveload_on = 1; bs_diag_on = 1;
            fprintf(stderr, "[sl#] ARMED fn=0x00f76bde print=3 none_lit=0x0016eb058\n");
            fflush(stderr);
        }
    }
}

/* ---- BS_HEAP_PROBE: lock-free guest malloc histogram (no host malloc) -----------------
 * Called only from thunk_malloc/thunk_free behind if (bs_heap_probe_on), so the
 * unset path costs one branch and emits nothing. Every counter is a relaxed
 * atomic; callers live in a 64-slot linear-probed table whose eight busiest
 * entries are printed in the periodic summaries.
 */
#define BS_HEAP_BUCKETS       8
#define BS_HEAP_CALLER_SLOTS 64
#define BS_HEAP_TOP_CALLERS   8

static unsigned long long s_bs_heap_bucket[BS_HEAP_BUCKETS];
static unsigned long long s_bs_heap_allocs, s_bs_heap_total_bytes;
static unsigned long long s_bs_heap_frees, s_bs_heap_free_bytes;
static uint32_t s_bs_heap_caller[BS_HEAP_CALLER_SLOTS];
static unsigned long long s_bs_heap_caller_count[BS_HEAP_CALLER_SLOTS];

static int bs_heap_bucket_of(uint32_t size) {
    if (size <= 16u)      return 0;
    if (size <= 64u)      return 1;
    if (size <= 256u)     return 2;
    if (size <= 1024u)    return 3;
    if (size <= 4096u)    return 4;
    if (size <= 65536u)   return 5;
    if (size <= 1048576u) return 6;
    return 7;
}

static void bs_heap_note_caller(uint32_t caller) {
    if (!caller) return;
    uint32_t slot = ((caller * 2654435761u) >> 26) & (BS_HEAP_CALLER_SLOTS - 1u);
    for (unsigned probe = 0; probe < BS_HEAP_CALLER_SLOTS; probe++) {
        unsigned idx = (slot + probe) & (BS_HEAP_CALLER_SLOTS - 1u);
        uint32_t seen = __atomic_load_n(&s_bs_heap_caller[idx], __ATOMIC_RELAXED);
        if (seen == caller) {
            __atomic_fetch_add(&s_bs_heap_caller_count[idx], 1ull, __ATOMIC_RELAXED);
            return;
        }
        if (seen == 0u) {
            uint32_t expected = 0u;
            if (__atomic_compare_exchange_n(&s_bs_heap_caller[idx], &expected, caller, 0,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                __atomic_fetch_add(&s_bs_heap_caller_count[idx], 1ull, __ATOMIC_RELAXED);
                return;
            }
            probe--; /* another thread claimed this slot: retest it as its caller */
        }
    }
}

static void bs_heap_print_summary(unsigned long long n) {
    uint32_t addr[BS_HEAP_TOP_CALLERS] = {0};
    unsigned long long cnt[BS_HEAP_TOP_CALLERS] = {0};
    for (unsigned i = 0; i < BS_HEAP_CALLER_SLOTS; i++) {
        uint32_t a = __atomic_load_n(&s_bs_heap_caller[i], __ATOMIC_RELAXED);
        unsigned long long c = __atomic_load_n(&s_bs_heap_caller_count[i], __ATOMIC_RELAXED);
        if (!a || !c) continue;
        int pos = BS_HEAP_TOP_CALLERS - 1;
        while (pos > 0 && cnt[pos - 1] < c) {
            cnt[pos] = cnt[pos - 1]; addr[pos] = addr[pos - 1]; pos--;
        }
        cnt[pos] = c; addr[pos] = a;
    }
    fprintf(stderr, "[bs-heap-sum] n=%llu allocs=%llu frees=%llu total_bytes=%llu free_bytes=%llu buckets=",
            n, __atomic_load_n(&s_bs_heap_allocs, __ATOMIC_RELAXED),
            __atomic_load_n(&s_bs_heap_frees, __ATOMIC_RELAXED),
            __atomic_load_n(&s_bs_heap_total_bytes, __ATOMIC_RELAXED),
            __atomic_load_n(&s_bs_heap_free_bytes, __ATOMIC_RELAXED));
    for (int b = 0; b < BS_HEAP_BUCKETS; b++)
        fprintf(stderr, "%s%llu", b ? "/" : "",
                __atomic_load_n(&s_bs_heap_bucket[b], __ATOMIC_RELAXED));
    fprintf(stderr, " callers=");
    for (int i = 0; i < BS_HEAP_TOP_CALLERS; i++)
        fprintf(stderr, "%s0x%08x:%llu", i ? "," : "", addr[i], cnt[i]);
    fprintf(stderr, "\n");
}

void bs_heap_record_alloc(uint32_t size, uint32_t caller) {
    const int bucket = bs_heap_bucket_of(size);
    __atomic_fetch_add(&s_bs_heap_bucket[bucket], 1ull, __ATOMIC_RELAXED);
    const unsigned long long n = __atomic_fetch_add(&s_bs_heap_allocs, 1ull, __ATOMIC_RELAXED) + 1ull;
    __atomic_fetch_add(&s_bs_heap_total_bytes, (unsigned long long)size, __ATOMIC_RELAXED);
    bs_heap_note_caller(caller);
    if ((n % 1000ull) == 0ull) {
        fprintf(stderr, "[bs-heap] n=%lu last_size=%lu bucket=%d caller=0x%08x total_bytes=%llu free_bytes=%llu\n",
                (unsigned long)n, (unsigned long)size, bucket, caller,
                __atomic_load_n(&s_bs_heap_total_bytes, __ATOMIC_RELAXED),
                __atomic_load_n(&s_bs_heap_free_bytes, __ATOMIC_RELAXED));
    }
    if ((n % 10000ull) == 0ull) bs_heap_print_summary(n);
}

void bs_heap_record_free(uint32_t bytes) {
    __atomic_fetch_add(&s_bs_heap_frees, 1ull, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s_bs_heap_free_bytes, (unsigned long long)bytes, __ATOMIC_RELAXED);
}

/* Post-call sample for InternalRead (0x008006d8). The shard calls
 *   InternalRead(out = ebp-0xe0, this, buf)      at x86_shard_527.c:4081
 * and then the completion virtual [[this]+0x58] at :4107, whose zero return takes the
 * no-work exit path. Reading the out-struct on the NEXT x86_call entry gives its
 * post-return state without touching the dispatch loop. */
static void sample_internal_read_return(X86Cpu* cpu, uint32_t target_vma) {
    static uint32_t s_read_out = 0, s_read_io = 0;
    static unsigned long s_read_n = 0;
    static pthread_t s_read_thread;
    if (s_read_out) {
        s_read_n++;
        if (s_read_n <= 6ul || (s_read_n % 500ul) == 0ul) {
            uint32_t vt = s_read_io ? MEM32(s_read_io) : 0u;
            fprintf(stderr,
                    "[readret#%lu] out=0x%08x th=0x%lx f0=%u f4=%u f8=0x%08x fc=%u f10=%u f14=%u io=0x%08x io_vt=0x%08x io_f10=%u io_f38=%u compl=0x%08x\n",
                    s_read_n, s_read_out, (unsigned long)s_read_thread,
                    MEM32(s_read_out), MEM32(s_read_out + 4u), MEM32(s_read_out + 8u),
                    MEM32(s_read_out + 0xcu), MEM32(s_read_out + 0x10u), MEM32(s_read_out + 0x14u),
                    s_read_io, vt, s_read_io ? MEM32(s_read_io + 0x10u) : 0u,
                    s_read_io ? MEM32(s_read_io + 0x38u) : 0u,
                    vt ? MEM32(vt + 0x58u) : 0u);
            fflush(NULL);
        }
        s_read_out = 0; s_read_io = 0;
    }
    if (target_vma == 0x008006d8u) {
        s_read_out = MEM32(cpu->esp + 4u);
        s_read_io  = MEM32(cpu->esp + 8u);
        s_read_thread = pthread_self();
    }
}

/* Precache predicate (0x00801e84): capture the requested range (n,p) and the
 * archive window/slot words on entry. A=[..]/B=[..] are the raw word pairs at
 * +0x30,+0x31 and +0x33,+0x34; winA/winB are the decompile's start,end pairs
 * (+0x30,+0x33 and +0x31,+0x34). last is +0x2e,+0x2f,+0x2d. */
static void sample_precache_predicate(X86Cpu* cpu, uint32_t target_vma) {
    static unsigned long s_pre2_n = 0;
    if (target_vma != 0x00801e84u) return;
    s_pre2_n++;
    if (s_pre2_n > 5ul && (s_pre2_n % 5000ul) != 0ul) return;

    const uint32_t t = MEM32(cpu->esp + 4u);
    const uint32_t n = MEM32(cpu->esp + 8u);
    const uint32_t p = MEM32(cpu->esp + 12u);
    const uint32_t raw_word_0x30 = MEM32(t + 0xC0u);
    const uint32_t raw_word_0x31 = MEM32(t + 0xC4u);
    const uint32_t raw_word_0x33 = MEM32(t + 0xCCu);
    const uint32_t raw_word_0x34 = MEM32(t + 0xD0u);
    const uint32_t idx_a = MEM32(t + 0xe4u);
    const uint32_t idx_b = MEM32(t + 0xe8u);
    const uint32_t sel3 = MEM32(t + 0xECu);
    fprintf(stderr,
            "[pre2#%lu] T=0x%08x n=0x%08x p=0x%08x vt=0x%08x "
            "A=[0x%08x,0x%08x] B=[0x%08x,0x%08x] "
            "winA=0x%08x,0x%08x winB=0x%08x,0x%08x "
            "last=0x%08x,0x%08x,0x%08x bufA=0x%08x bufB=0x%08x "
            "idxA=%u idxB=%u pendA=0x%08x pendB=0x%08x f3f=0x%08x "
            "sel3=%u pendC=0x%08x\n",
            s_pre2_n, t, n, p, MEM32(t),
            raw_word_0x30, raw_word_0x31, raw_word_0x33, raw_word_0x34,
            raw_word_0x30, raw_word_0x33, raw_word_0x31, raw_word_0x34,
            MEM32(t + 0xB8u), MEM32(t + 0xBCu), MEM32(t + 0xB4u),
            MEM32(t + 0xD8u), MEM32(t + 0xDCu),
            idx_a, idx_b,
            MEM32(t + 4u * idx_a + 0xf0u),
            MEM32(t + 4u * idx_b + 0xf0u),
            MEM32(t + 0xFCu),
            sel3, MEM32(t + 4u * sel3 + 0xf0u));
    fflush(NULL);
}

/* Precache predicate (0x00801e84) entry probe. expect_ret is derived only from
 * entry state (clamp by T+0xAC, then the window/pending-slot logic); eax_next is
 * the raw cpu->eax at the next x86_call entry and is NOT the predicate's return.
 * expect_ret=2 is printed as "unknown": the predicate issues a read in that
 * branch and re-reads the pending words, so entry state cannot predict the return.
 * pendC (T+0xEC selector -> +0xF0 slot) also participates in the FUN_00801a50
 * spin: when it is nonzero the return is unpredictable, so it is "unknown" too.
 * All state is __thread so sample ids cannot race across guest threads. */
static void sample_precache_return(X86Cpu* cpu, uint32_t target_vma) {
    static __thread unsigned long s_pre2ret_entry_n = 0ul;  /* Precache entries */
    static __thread unsigned long s_pre2ret_n = 0ul;         /* printed lines */
    static __thread int s_pre2ret_pending = 0;
    static __thread int s_pre2ret_sampled = 0;
    static __thread uint32_t s_pre2ret_caller = 0u;
    static __thread uint32_t s_pre2ret_t = 0u;
    static __thread uint32_t s_pre2ret_n_arg = 0u;
    static __thread uint32_t s_pre2ret_p = 0u;
    static __thread uint32_t s_pre2ret_pend_a = 0u;
    static __thread uint32_t s_pre2ret_pend_b = 0u;
    static __thread uint32_t s_pre2ret_pend_c = 0u;
    static __thread uint32_t s_pre2ret_win_a = 0u;
    static __thread uint32_t s_pre2ret_win_a_end = 0u;
    static __thread uint32_t s_pre2ret_win_b = 0u;
    static __thread uint32_t s_pre2ret_win_b_end = 0u;
    static __thread uint32_t s_pre2ret_f3f = 0u;
    static __thread int s_pre2ret_inside = 0;
    static __thread int s_pre2ret_expect_ret = 0;

    if (s_pre2ret_pending) {
        if (s_pre2ret_sampled) {
            s_pre2ret_n++;
            fprintf(stderr,
                    "[pre2ret#%lu] eax_next=0x%08x expect_ret=%s th=0x%lx "
                    "caller=0x%08x T=0x%08x n=0x%08x p=0x%08x "
                    "pendA=0x%08x pendB=0x%08x pendC=0x%08x "
                    "winA=0x%08x..0x%08x "
                    "winB=0x%08x..0x%08x inside=%d f3f=0x%08x\n",
                    s_pre2ret_n, cpu->eax,
                    s_pre2ret_expect_ret == 2 ? "unknown" :
                    (s_pre2ret_expect_ret ? "1" : "0"),
                    (unsigned long)pthread_self(),
                    s_pre2ret_caller, s_pre2ret_t, s_pre2ret_n_arg, s_pre2ret_p,
                    s_pre2ret_pend_a, s_pre2ret_pend_b, s_pre2ret_pend_c,
                    s_pre2ret_win_a, s_pre2ret_win_a_end,
                    s_pre2ret_win_b, s_pre2ret_win_b_end,
                    s_pre2ret_inside, s_pre2ret_f3f);
            fflush(NULL);
        }
        s_pre2ret_pending = 0;
    }

    if (target_vma != 0x00801e84u) return;

    s_pre2ret_entry_n++;
    s_pre2ret_sampled =
        (s_pre2ret_entry_n <= 30ul || (s_pre2ret_entry_n % 500ul) == 0ul) ? 1 : 0;

    const uint32_t t = MEM32(cpu->esp + 4u);
    const uint32_t n = MEM32(cpu->esp + 8u);
    const uint32_t p = MEM32(cpu->esp + 12u);
    uint32_t p_clamped = p;
    const uint32_t limit = MEM32(t + 0xACu);
    if (limit < n + p_clamped) p_clamped = limit - n;

    const uint32_t win_a = MEM32(t + 0xC0u);
    const uint32_t win_a_end = MEM32(t + 0xCCu);
    const uint32_t win_b = MEM32(t + 0xC4u);
    const uint32_t win_b_end = MEM32(t + 0xD0u);
    const uint32_t pend_a = MEM32(t + 4u * MEM32(t + 0xE4u) + 0xF0u);
    const uint32_t pend_b = MEM32(t + 4u * MEM32(t + 0xE8u) + 0xF0u);
    const uint32_t sel3 = MEM32(t + 0xECu);
    const uint32_t pend_c = MEM32(t + 4u * sel3 + 0xF0u);

    if (pend_c != 0u) {
        s_pre2ret_expect_ret = 2;
    } else if (p_clamped == 0u) {
        s_pre2ret_expect_ret = 1;
    } else if (n >= win_a && n < win_a_end &&
               (n + p_clamped <= win_a_end || win_a_end == win_b)) {
        s_pre2ret_expect_ret = (pend_a == 0u) &&
                               (n + p_clamped <= win_a_end ? 1 : (pend_b == 0u));
    } else if (pend_a != 0u || pend_b != 0u) {
        s_pre2ret_expect_ret = 0;
    } else {
        /* Issues a read and re-reads pending words; entry state cannot predict return. */
        s_pre2ret_expect_ret = 2;  /* printed as "unknown" (not a 0/1 return) */
    }

    s_pre2ret_caller = MEM32(cpu->esp);
    s_pre2ret_t = t;
    s_pre2ret_n_arg = n;
    s_pre2ret_p = p;
    s_pre2ret_pend_a = pend_a;
    s_pre2ret_pend_b = pend_b;
    s_pre2ret_pend_c = pend_c;
    s_pre2ret_win_a = win_a;
    s_pre2ret_win_a_end = win_a_end;
    s_pre2ret_win_b = win_b;
    s_pre2ret_win_b_end = win_b_end;
    s_pre2ret_f3f = MEM32(t + 0xFCu);
    s_pre2ret_inside = (n >= win_a && (n + p) <= win_a_end) ? 1 : 0;
    s_pre2ret_pending = 1;
}

/* InternalRead (0x008006d8) entry: out/this, the calling thread, the async
 * system's thread-affinity words and the completion-array data pointer.
 * First 8 entries + every 2000th. */
static void sample_internal_read_entry(X86Cpu* cpu, uint32_t target_vma) {
    static unsigned long s_readtx_n = 0;
    if (target_vma != 0x008006d8u) return;
    s_readtx_n++;
    if (s_readtx_n > 8ul && (s_readtx_n % 2000ul) != 0ul) return;

    const uint32_t out_struct = MEM32(cpu->esp + 4u);
    const uint32_t async_this = MEM32(cpu->esp + 8u);
    const unsigned long thread_id = (unsigned long)pthread_self();
    fprintf(stderr,
            "[readtx#%lu] out=0x%08x this=0x%08x th=0x%lx "
            "this4c=0x%08x this5c=0x%08x this68=0x%08x array=0x%08x\n",
            s_readtx_n, out_struct, async_this, thread_id,
            async_this ? MEM32(async_this + 0x4cu) : 0u,
            async_this ? MEM32(async_this + 0x5cu) : 0u,
            async_this ? MEM32(async_this + 0x68u) : 0u,
            async_this ? MEM32(async_this + 0x48u) : 0u);
    fflush(NULL);
}

/* FAsyncIOSystemBase::Run (0x00801052) entry: this plus its +0x5c/+0x68/+0x4c/+0x48
 * words. First 4 entries + every 5000th. */
static void sample_async_io_run(X86Cpu* cpu, uint32_t target_vma) {
    static unsigned long s_run_n = 0;
    if (target_vma != 0x00801052u) return;
    s_run_n++;
    if (s_run_n > 4ul && (s_run_n % 5000ul) != 0ul) return;

    const uint32_t async_this = MEM32(cpu->esp + 4u);
    fprintf(stderr,
            "[run#%lu] this=0x%08x this5c=0x%08x this68=0x%08x "
            "this4c=0x%08x this48=0x%08x\n",
            s_run_n, async_this,
            async_this ? MEM32(async_this + 0x5cu) : 0u,
            async_this ? MEM32(async_this + 0x68u) : 0u,
            async_this ? MEM32(async_this + 0x4cu) : 0u,
            async_this ? MEM32(async_this + 0x48u) : 0u);
    fflush(NULL);
}

/* FAsyncIOSystemBase::FAsyncIORequestCompletion::Issue (0x0086d82c) entry:
 * this plus its first four words. First 8 entries + every 2000th. */
static void sample_io_request_completion_issue(X86Cpu* cpu, uint32_t target_vma) {
    static unsigned long s_issue_n = 0;
    if (target_vma != 0x0086d82cu) return;
    s_issue_n++;
    if (s_issue_n > 8ul && (s_issue_n % 2000ul) != 0ul) return;

    const uint32_t completion_this = MEM32(cpu->esp + 4u);
    fprintf(stderr,
            "[issue#%lu] this=0x%08x f0=0x%08x f4=0x%08x f8=0x%08x fc=0x%08x\n",
            s_issue_n, completion_this,
            completion_this ? MEM32(completion_this + 0x0u) : 0u,
            completion_this ? MEM32(completion_this + 0x4u) : 0u,
            completion_this ? MEM32(completion_this + 0x8u) : 0u,
            completion_this ? MEM32(completion_this + 0xcu) : 0u);
    fflush(NULL);
}

/* Thread shell that calls Run (0x008016a2) entry: arg + calling thread. First 8 only. */
static void sample_async_io_thread_shell(X86Cpu* cpu, uint32_t target_vma) {
    static unsigned long s_pumpth_n = 0;
    if (target_vma != 0x008016a2u) return;
    s_pumpth_n++;
    if (s_pumpth_n > 8ul) return;

    const uint32_t thread_arg = MEM32(cpu->esp + 4u);
    fprintf(stderr, "[pumpth#%lu] arg=0x%08x th=0x%lx\n",
            s_pumpth_n, thread_arg, (unsigned long)pthread_self());
    fflush(NULL);
}


/* Fence handshake timeline (0x0067ee6a Sync -> 0x0005522a cond wait ->
 * 0x00055aa4 / 0x00055098 / 0x00862738 signal). One env-gated group; all
 * counters and the pending post-call capture are __thread. Post-call eax is
 * raw: the next x86_call entry may be an intervening call, not the wait's
 * return, so it is labelled eax_raw and never interpreted here. */
static uint64_t fence_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static int fence_sample_slot(unsigned long n) {
    return n <= 60ul || (n % 100ul) == 0ul;
}

static void sample_fence_sync(X86Cpu* cpu, uint32_t target_vma) {
    static __thread unsigned long s_fence_sync_n = 0ul;
    if (target_vma != 0x0067ee6au) return;
    s_fence_sync_n++;
    if (!fence_sample_slot(s_fence_sync_n)) return;
    fprintf(stderr,
            "[fence-sync#%lu] now_us=%llu th=0x%lx this=0x%08x g774=0x%08x g778=0x%08x\n",
            s_fence_sync_n, (unsigned long long)fence_now_us(),
            (unsigned long)pthread_self(),
            MEM32(cpu->esp + 4u), MEM32(0x01cae774u), MEM32(0x01cae778u));
    fflush(NULL);
}

static void sample_fence_wait_return(X86Cpu* cpu, uint32_t target_vma) {
    static __thread unsigned long s_fence_wait_n = 0ul;
    static __thread unsigned long s_fence_wret_n = 0ul;
    static __thread int s_fence_wret_pending = 0;
    static __thread int s_fence_wret_sampled = 0;
    static __thread uint64_t s_fence_wait_start_us = 0ull;

    if (s_fence_wret_pending) {
        s_fence_wret_n++;
        if (s_fence_wret_sampled) {
            const uint64_t now_us = fence_now_us();
            fprintf(stderr,
                    "[fence-wret#%lu] now_us=%llu elapsed_us=%llu eax_raw=0x%08x th=0x%lx\n",
                    s_fence_wret_n, (unsigned long long)now_us,
                    (unsigned long long)(now_us - s_fence_wait_start_us),
                    (unsigned int)cpu->eax, (unsigned long)pthread_self());
            fflush(NULL);
        }
        s_fence_wret_pending = 0;
    }

    if (target_vma != 0x0005522au) return;
    const uint64_t entry_us = fence_now_us();
    s_fence_wait_n++;
    s_fence_wret_sampled = fence_sample_slot(s_fence_wait_n);
    if (s_fence_wret_sampled) {
        fprintf(stderr,
                "[fence-wait#%lu] now_us=%llu th=0x%lx a0=0x%08x a1=0x%08x a2=0x%08x\n",
                s_fence_wait_n, (unsigned long long)entry_us,
                (unsigned long)pthread_self(),
                MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u), MEM32(cpu->esp + 12u));
        fflush(NULL);
    }
    s_fence_wait_start_us = entry_us;
    s_fence_wret_pending = 1;
}

static void sample_fence_signal(X86Cpu* cpu, uint32_t target_vma) {
    static __thread unsigned long s_fence_sig_n = 0ul;
    if (target_vma != 0x00055aa4u && target_vma != 0x00055098u &&
        target_vma != 0x00862738u) return;
    s_fence_sig_n++;
    if (!fence_sample_slot(s_fence_sig_n)) return;

    const uint32_t event = MEM32(cpu->esp + 4u);
    const int plausible = event != 0u && event < 0x78000000u;
    fprintf(stderr,
            "[fence-sig#%lu] at=0x%08x now_us=%llu th=0x%lx this=0x%08x f41c=0x%08x f470=0x%08x\n",
            s_fence_sig_n, target_vma, (unsigned long long)fence_now_us(),
            (unsigned long)pthread_self(), event,
            plausible ? MEM32(event + 0x41cu) : 0u,
            plausible ? MEM32(event + 0x470u) : 0u);
    fflush(NULL);
}

static void sample_fence_handshake(X86Cpu* cpu, uint32_t target_vma) {
    sample_fence_sync(cpu, target_vma);
    sample_fence_wait_return(cpu, target_vma);
    sample_fence_signal(cpu, target_vma);
}

/* Loading-screen loop probe group (P1). Gated by the existing env-derived
 * s_async_log: with BS_DIAG/BS_ASYNC_LOG unset bs_diag_on_call is not reached,
 * so this group does not run. All counters are __thread so sample ids cannot
 * race across guest threads. The run ends on SIGALRM (no destructor/atexit
 * flush), so every sampled line carries its running total. */
static uint32_t loop_probe_word(uint32_t base, uint32_t offset) {
    const volatile uint32_t* word = (const volatile uint32_t*)MEMPTR(base + offset);
    return word ? (uint32_t)*word : 0u;
}

static void loop_probe_print_args(const char* prefix, unsigned long n,
                                  uint32_t at, X86Cpu* cpu) {
    fprintf(stderr,
            "[%s#%lu] at=0x%08x th=0x%lx a0=0x%08x a1=0x%08x a2=0x%08x a3=0x%08x\n",
            prefix, n, at, (unsigned long)pthread_self(),
            MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u),
            MEM32(cpu->esp + 12u), MEM32(cpu->esp + 16u));
    fflush(NULL);
}

static void loop_probe_print_loader(const char* prefix, unsigned long n,
                                    uint32_t at, uint32_t loader) {
    fprintf(stderr,
            "[%s#%lu] at=0x%08x th=0x%lx loader=0x%08x vt=0x%08x "
            "f6a4=0x%08x f6a8=0x%08x f670=0x%08x f658=0x%08x "
            "fc=0x%08x f400=0x%08x\n",
            prefix, n, at, (unsigned long)pthread_self(), loader,
            loop_probe_word(loader, 0u),
            loop_probe_word(loader, 0x6a4u), loop_probe_word(loader, 0x6a8u),
            loop_probe_word(loader, 0x670u), loop_probe_word(loader, 0x658u),
            loop_probe_word(loader, 0xfcu), loop_probe_word(loader, 0x400u));
    fflush(NULL);
}

static void sample_loader_loop(X86Cpu* cpu, uint32_t target_vma) {
    static __thread unsigned long s_loopwrap_n = 0ul;
    static __thread unsigned long s_loopfn_n = 0ul;
    static __thread unsigned long s_loopstep_n = 0ul;
    static __thread unsigned long s_budget_n = 0ul;
    static __thread unsigned long s_pkgcheck_n = 0ul;
    static __thread unsigned long s_exitok_n = 0ul;
    static __thread unsigned long s_reasctor_n = 0ul;
    static __thread unsigned long s_reenterfn_n = 0ul;
    static __thread unsigned long s_vtx_dd6c_n = 0ul;
    static __thread unsigned long s_vtx_de8e_n = 0ul;
    static __thread unsigned long s_vtx_a5ae_n = 0ul;

    if (target_vma == 0x0082c4f2u) {
        if (++s_loopwrap_n <= 20ul)
            loop_probe_print_args("loopwrap", s_loopwrap_n, target_vma, cpu);
        return;
    }
    if (target_vma == 0x007fd980u) {
        if (++s_loopfn_n <= 20ul)
            loop_probe_print_loader("loopfn", s_loopfn_n, target_vma, MEM32(cpu->esp + 4u));
        return;
    }
    if (target_vma == 0x0082c5f2u) {
        s_loopstep_n++;
        if (s_loopstep_n <= 20ul || (s_loopstep_n % 2000ul) == 0ul)
            loop_probe_print_loader("loopstep", s_loopstep_n, target_vma, MEM32(cpu->esp + 4u));
        return;
    }
    if (target_vma == 0x0082eca0u) {
        if (++s_budget_n <= 10ul) loop_probe_print_args("budget", s_budget_n, target_vma, cpu);
        return;
    }
    if (target_vma == 0x0082e23au) {
        if (++s_pkgcheck_n <= 10ul) loop_probe_print_args("pkgcheck", s_pkgcheck_n, target_vma, cpu);
        return;
    }
    if (target_vma == 0x0082e3e2u) {
        if (++s_exitok_n <= 10ul) loop_probe_print_args("exitok", s_exitok_n, target_vma, cpu);
        return;
    }
    if (target_vma == 0x0080175cu) {
        if (++s_reasctor_n <= 10ul) loop_probe_print_args("reasctor", s_reasctor_n, target_vma, cpu);
        return;
    }
    if (target_vma == 0x0082d7ecu) {
        if (++s_reenterfn_n <= 10ul) loop_probe_print_args("reenterfn", s_reenterfn_n, target_vma, cpu);
        return;
    }
    if (target_vma == 0x0082dd6cu) {
        if (++s_vtx_dd6c_n <= 5ul) loop_probe_print_args("vtx", s_vtx_dd6c_n, target_vma, cpu);
        return;
    }
    if (target_vma == 0x0082de8eu) {
        if (++s_vtx_de8e_n <= 5ul) loop_probe_print_args("vtx", s_vtx_de8e_n, target_vma, cpu);
        return;
    }
    if (target_vma == 0x00a9a5aeu) {
        if (++s_vtx_a5ae_n <= 5ul) loop_probe_print_args("vtx", s_vtx_a5ae_n, target_vma, cpu);
        return;
    }
}

/* Loading-screen close probe group (P2). Same env gate as P1; all counters
 * and the pending post-call capture are __thread. eax after 0x00f87004 is
 * read at the NEXT x86_call entry, so it is labelled eax_raw. */
static void sample_loading_screen(X86Cpu* cpu, uint32_t target_vma) {
    static __thread unsigned long s_lscreen_n = 0ul;
    static __thread unsigned long s_lsclass_n = 0ul;
    static __thread unsigned long s_lsret_n = 0ul;
    static __thread unsigned long s_lsadv_n = 0ul;
    static __thread int s_lsret_pending = 0;
    static __thread int s_lsret_sampled = 0;
    static __thread uint64_t s_lsret_start_us = 0ull;
    static __thread uint32_t s_lsret_viewport = 0u;

    if (s_lsret_pending) {
        s_lsret_n++;
        if (s_lsret_sampled) {
            const uint64_t now_us = fence_now_us();
            fprintf(stderr,
                    "[lsret#%lu] now_us=%llu elapsed_us=%llu eax_raw=0x%08x th=0x%lx vp=0x%08x f144=0x%08x\n",
                    s_lsret_n, (unsigned long long)now_us,
                    (unsigned long long)(now_us - s_lsret_start_us),
                    (unsigned int)cpu->eax, (unsigned long)pthread_self(),
                    s_lsret_viewport, loop_probe_word(s_lsret_viewport, 0x144u));
            fflush(NULL);
        }
        s_lsret_pending = 0;
    }

    if (target_vma == 0x0137fa98u) {
        s_lscreen_n++;
        if (s_lscreen_n > 30ul && (s_lscreen_n % 500ul) != 0ul) return;
        const uint32_t viewport = MEM32(cpu->esp + 4u);
        const uint32_t movie = loop_probe_word(viewport, 0x13cu);
        const int movie_ok = movie != 0u && movie < 0x78000000u;
        fprintf(stderr,
                "[lscreen#%lu] now_us=%llu th=0x%lx vp=0x%08x f144=0x%08x f140=0x%08x "
                "f12c=0x%02x movie=0x%08x m184=0x%08x m190=0x%08x "
                "g_ccf4=0x%08x g_d5c8=0x%08x g_5194=0x%08x q80=0x%08x q88=0x%08x\n",
                s_lscreen_n, (unsigned long long)fence_now_us(),
                (unsigned long)pthread_self(), viewport,
                loop_probe_word(viewport, 0x144u), loop_probe_word(viewport, 0x140u),
                loop_probe_word(viewport, 0x12cu) & 0x48u,
                movie,
                movie_ok ? loop_probe_word(movie, 0x184u) : 0u,
                movie_ok ? loop_probe_word(movie, 0x190u) : 0u,
                MEM32(0x01a3ccf4u), MEM32(0x01a3d5c8u), MEM32(0x01a45194u),
                MEM32(0x01bcfe80u), MEM32(0x01bcfe88u));
        fflush(NULL);
        return;
    }
    if (target_vma == 0x00f87004u) {
        s_lsclass_n++;
        if (s_lsclass_n <= 20ul || (s_lsclass_n % 200ul) == 0ul) {
            fprintf(stderr,
                    "[lsclass#%lu] now_us=%llu th=0x%lx a0=0x%08x a1=0x%08x a2=0x%08x a3=0x%08x q80=0x%08x q88=0x%08x\n",
                    s_lsclass_n, (unsigned long long)fence_now_us(),
                    (unsigned long)pthread_self(),
                    MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u),
                    MEM32(cpu->esp + 12u), MEM32(cpu->esp + 16u),
                    MEM32(0x01bcfe80u), MEM32(0x01bcfe88u));
            fflush(NULL);
        }
        s_lsret_sampled = s_lsret_n < 20ul;
        s_lsret_start_us = fence_now_us();
        s_lsret_viewport = MEM32(cpu->esp + 4u);
        s_lsret_pending = 1;
        return;
    }
    if (target_vma == 0x005d2feau) {
        s_lsadv_n++;
        if (s_lsadv_n > 20ul && (s_lsadv_n % 500ul) != 0ul) return;
        union { uint32_t bits; float value; } delta;
        delta.bits = MEM32(cpu->esp + 8u);
        fprintf(stderr,
                "[lsadv#%lu] now_us=%llu th=0x%lx this=0x%08x delta=%.6f g_d5c8=0x%08x g_ccf4=0x%08x\n",
                s_lsadv_n, (unsigned long long)fence_now_us(),
                (unsigned long)pthread_self(), MEM32(cpu->esp + 4u),
                (double)delta.value, MEM32(0x01a3d5c8u), MEM32(0x01a3ccf4u));
        fflush(NULL);
        return;
    }
}

/* DeltaTime chain probe group. Host mach_absolute_time is read only through
 * <mach/mach_time.h>; the guest thunk is never called here. All counters and
 * the pending post-call capture are __thread. */
static void sample_delta_time_chain(X86Cpu* cpu, uint32_t target_vma) {
    static __thread unsigned long s_dt_n = 0ul;
    static __thread unsigned long s_dtg_n = 0ul;
    static __thread unsigned long s_tstamp_n = 0ul;
    static __thread int s_tstamp_pending = 0;
    static __thread int s_tstamp_sampled = 0;
    static __thread uint32_t s_tstamp_result_ptr = 0u;

    if (s_tstamp_pending) {
        s_tstamp_n++;
        if (s_tstamp_sampled) {
            const uint64_t host_ticks = mach_absolute_time();
            uint32_t host_ticks_low = 0u;
            memcpy(&host_ticks_low, &host_ticks, sizeof(host_ticks_low));
            fprintf(stderr,
                    "[tstamp#%lu] now_us=%llu th=0x%lx ptr=0x%08x lo=0x%08x hi=0x%08x host_lo=0x%08x\n",
                    s_tstamp_n, (unsigned long long)fence_now_us(),
                    (unsigned long)pthread_self(), s_tstamp_result_ptr,
                    loop_probe_word(s_tstamp_result_ptr, 0u),
                    loop_probe_word(s_tstamp_result_ptr, 4u), host_ticks_low);
            fflush(NULL);
        }
        s_tstamp_pending = 0;
    }

    if (target_vma == 0x00b02424u) {
        s_dt_n++;
        if (s_dt_n > 30ul && (s_dt_n % 500ul) != 0ul) return;
        union { uint32_t bits; float value; } delta_time;
        delta_time.bits = MEM32(cpu->esp + 8u);
        fprintf(stderr,
                "[dt#%lu] now_us=%llu th=0x%lx this=0x%08x dt=%.9f tslo=0x%08x tshi=0x%08x faclo=0x%08x fachi=0x%08x\n",
                s_dt_n, (unsigned long long)fence_now_us(),
                (unsigned long)pthread_self(), MEM32(cpu->esp + 4u),
                (double)delta_time.value,
                MEM32(0x01cb6968u), MEM32(0x01cb6968u + 4u),
                MEM32(0x01bef768u), MEM32(0x01bef768u + 4u));
        fflush(NULL);
        if ((s_dt_n % 500ul) == 0ul) {
            s_dtg_n++;
            fprintf(stderr,
                    "[dtg#%lu] now_us=%llu th=0x%lx p668=0x%08x f768lo=0x%08x f768hi=0x%08x "
                    "tslo=0x%08x tshi=0x%08x thrlo=0x%08x thrhi=0x%08x\n",
                    s_dtg_n, (unsigned long long)fence_now_us(),
                    (unsigned long)pthread_self(), MEM32(0x01a3d668u),
                    MEM32(0x01bef768u), MEM32(0x01bef768u + 4u),
                    MEM32(0x01cb6968u), MEM32(0x01cb6968u + 4u),
                    MEM32(0x016ac988u), MEM32(0x016ac988u + 4u));
            fflush(NULL);
        }
        return;
    }
    if (target_vma == 0x0003f7f5u) {
        s_tstamp_sampled = s_tstamp_n < 12ul;
        s_tstamp_result_ptr = MEM32(cpu->esp + 4u);
        s_tstamp_pending = 1;
        return;
    }
}

/* Movie-start gate probe group. All counters and the pending post-call
 * capture are __thread; eax after 0x0119375e is read at the NEXT x86_call
 * entry and is labelled eax_raw. msset is emitted alongside each ms sample
 * because 0x0137ec6d is mid-function and unreachable from x86_call. */
static void sample_movie_start(X86Cpu* cpu, uint32_t target_vma) {
    static __thread unsigned long s_ms_n = 0ul;
    static __thread unsigned long s_msset_n = 0ul;
    static __thread unsigned long s_msb_n = 0ul;
    static __thread unsigned long s_msret_n = 0ul;
    static __thread unsigned long s_msclr_n = 0ul;
    static __thread unsigned long s_dt2_n = 0ul;
    static __thread int s_msret_pending = 0;
    static __thread int s_msret_sampled = 0;
    static __thread uint64_t s_msret_start_us = 0ull;
    static __thread uint32_t s_msret_viewport = 0u;

    if (s_msret_pending) {
        s_msret_n++;
        if (s_msret_sampled) {
            const uint64_t now_us = fence_now_us();
            fprintf(stderr,
                    "[msret#%lu] now_us=%llu elapsed_us=%llu eax_raw=0x%08x th=0x%lx vp=0x%08x f13c=0x%08x\n",
                    s_msret_n, (unsigned long long)now_us,
                    (unsigned long long)(now_us - s_msret_start_us),
                    (unsigned int)cpu->eax, (unsigned long)pthread_self(),
                    s_msret_viewport, loop_probe_word(s_msret_viewport, 0x13cu));
            fflush(NULL);
        }
        s_msret_pending = 0;
    }

    if (target_vma == 0x013a1dbau) {
        s_ms_n++;
        if (s_ms_n > 20ul && (s_ms_n % 500ul) != 0ul) return;
        const uint32_t arg0 = MEM32(cpu->esp + 4u);
        const uint32_t engine = bs_gengine();   /* the OBJECT, not the slot */
        const int engine_ok = engine != 0u && engine < 0x78000000u;
        fprintf(stderr,
                "[ms#%lu] now_us=%llu th=0x%lx a0=0x%08x a1=0x%08x a2=0x%08x a3=0x%08x "
                "engine=0x%08x engine1bc=0x%08x\n",
                s_ms_n, (unsigned long long)fence_now_us(),
                (unsigned long)pthread_self(), arg0,
                MEM32(cpu->esp + 8u), MEM32(cpu->esp + 12u), MEM32(cpu->esp + 16u),
                engine, engine_ok ? loop_probe_word(engine, 0x1bcu) : 0u);
        fflush(NULL);
        s_msset_n++;
        fprintf(stderr,
                "[msset#%lu] now_us=%llu th=0x%lx engine=0x%08x vp=0x%08x f13c=0x%08x\n",
                s_msset_n, (unsigned long long)fence_now_us(),
                (unsigned long)pthread_self(), engine, arg0,
                loop_probe_word(arg0, 0x13cu));
        fflush(NULL);
        return;
    }
    if (target_vma == 0x0137eb28u) {
        s_msb_n++;
        if (s_msb_n > 20ul && (s_msb_n % 500ul) != 0ul) return;
        fprintf(stderr,
                "[msb#%lu] now_us=%llu th=0x%lx a0=0x%08x a1=0x%08x a2=0x%08x a3=0x%08x\n",
                s_msb_n, (unsigned long long)fence_now_us(),
                (unsigned long)pthread_self(),
                MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u),
                MEM32(cpu->esp + 12u), MEM32(cpu->esp + 16u));
        fflush(NULL);
        return;
    }
    if (target_vma == 0x0119375eu) {
        s_msret_sampled = s_msret_n < 20ul;
        s_msret_start_us = fence_now_us();
        s_msret_viewport = MEM32(cpu->esp + 4u);
        s_msret_pending = 1;
        return;
    }
    if (target_vma == 0x0137eed6u) {
        s_msclr_n++;
        if (s_msclr_n > 20ul) return;
        fprintf(stderr,
                "[msclr#%lu] now_us=%llu th=0x%lx a0=0x%08x a1=0x%08x a2=0x%08x a3=0x%08x\n",
                s_msclr_n, (unsigned long long)fence_now_us(),
                (unsigned long)pthread_self(),
                MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u),
                MEM32(cpu->esp + 12u), MEM32(cpu->esp + 16u));
        fflush(NULL);
        return;
    }
    if (target_vma == 0x008b7a96u) {
        s_dt2_n++;
        if (s_dt2_n > 10ul && (s_dt2_n % 1000ul) != 0ul) return;
        fprintf(stderr,
                "[dt2#%lu] now_us=%llu th=0x%lx a0=0x%08x a1=0x%08x a2=0x%08x a3=0x%08x\n",
                s_dt2_n, (unsigned long long)fence_now_us(),
                (unsigned long)pthread_self(),
                MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u),
                MEM32(cpu->esp + 12u), MEM32(cpu->esp + 16u));
        fflush(NULL);
        return;
    }
}

/* GFx delta argument probe group. The same stack slot is printed three ways:
 * raw u32, reinterpreted float, and the 8 bytes at esp+8 as a double. All
 * counters are __thread. */
static void gfx_delta_print(const char* prefix, unsigned long n, X86Cpu* cpu) {
    const uint32_t raw_lo = MEM32(cpu->esp + 8u);
    const uint32_t raw_hi = MEM32(cpu->esp + 12u);
    const uint64_t raw_bits = (uint64_t)raw_lo | ((uint64_t)raw_hi << 32);
    float as_float = 0.0f;
    double as_double = 0.0;
    memcpy(&as_float, &raw_lo, sizeof(as_float));
    memcpy(&as_double, &raw_bits, sizeof(as_double));
    fprintf(stderr,
            "[%s#%lu] now_us=%llu th=0x%lx caller=0x%08x this=0x%08x raw=0x%08x hi=0x%08x "
            "as_float=%.9f as_double=%.9f\n",
            prefix, n, (unsigned long long)fence_now_us(),
            (unsigned long)pthread_self(), MEM32(cpu->esp), MEM32(cpu->esp + 4u),
            raw_lo, raw_hi, (double)as_float, as_double);
    fflush(NULL);
}

static void sample_gfx_delta(X86Cpu* cpu, uint32_t target_vma) {
    static __thread unsigned long s_gfx_n = 0ul;
    static __thread unsigned long s_vp_n = 0ul;
    static __thread unsigned long s_gfxc_n = 0ul;
    static __thread unsigned long s_gfxe_n = 0ul;

    if (target_vma == 0x005d2feau) {
        s_gfx_n++;
        if (s_gfx_n <= 20ul || (s_gfx_n % 200ul) == 0ul)
            gfx_delta_print("gfx", s_gfx_n, cpu);
        return;
    }
    if (target_vma == 0x0137fa98u) {
        s_vp_n++;
        if (s_vp_n <= 20ul || (s_vp_n % 200ul) == 0ul)
            gfx_delta_print("vp", s_vp_n, cpu);
        return;
    }
    if (target_vma == 0x00c077f2u) {
        s_gfxc_n++;
        if (s_gfxc_n <= 20ul) gfx_delta_print("gfxc", s_gfxc_n, cpu);
        return;
    }
    if (target_vma == 0x005c8e86u) {
        s_gfxe_n++;
        if (s_gfxe_n <= 20ul) gfx_delta_print("gfxe", s_gfxe_n, cpu);
        return;
    }
}

/* Tick-caller probe group. param_2 is the second cdecl argument (esp+8),
 * printed both as raw u32 and reinterpreted float. All counters are __thread. */
static void tick_caller_print(const char* prefix, unsigned long n, X86Cpu* cpu) {
    const uint32_t param_2 = MEM32(cpu->esp + 8u);
    float param_2_float = 0.0f;
    memcpy(&param_2_float, &param_2, sizeof(param_2_float));
    fprintf(stderr,
            "[%s#%lu] now_us=%llu th=0x%lx caller=0x%08x a0=0x%08x a1=0x%08x "
            "a2=0x%08x a3=0x%08x p2=0x%08x p2_float=%.9f slot=0x%08x\n",
            prefix, n, (unsigned long long)fence_now_us(),
            (unsigned long)pthread_self(), MEM32(cpu->esp),
            MEM32(cpu->esp + 4u), param_2, MEM32(cpu->esp + 12u),
            MEM32(cpu->esp + 16u), param_2, (double)param_2_float,
            MEM32(0x0267102cu));
    fflush(NULL);
}

static void sample_tick_caller(X86Cpu* cpu, uint32_t target_vma) {
    static __thread unsigned long s_tickcaller_n = 0ul;
    static __thread unsigned long s_tickfn_n = 0ul;
    static __thread unsigned long s_slot_n = 0ul;

    if (target_vma == 0x00f6b062u) {
        s_tickcaller_n++;
        if (s_tickcaller_n <= 10ul || (s_tickcaller_n % 500ul) == 0ul)
            tick_caller_print("tickcaller", s_tickcaller_n, cpu);
        return;
    }
    if (target_vma == 0x00b0f6eeu) {
        s_tickfn_n++;
        if (s_tickfn_n <= 10ul || (s_tickfn_n % 500ul) == 0ul)
            tick_caller_print("tickfn", s_tickfn_n, cpu);
        return;
    }
    if (target_vma == 0x005d2feau) {
        s_slot_n++;
        if (s_slot_n <= 6ul || (s_slot_n % 500ul) == 0ul) {
            const uint32_t raw_delta = MEM32(cpu->esp + 8u);
            float delta = 0.0f;
            memcpy(&delta, &raw_delta, sizeof(delta));
            fprintf(stderr,
                    "[slot#%lu] now_us=%llu th=0x%lx slot0=0x%08x slot4=0x%08x delta=%.9f\n",
                    s_slot_n, (unsigned long long)fence_now_us(),
                    (unsigned long)pthread_self(), MEM32(0x0267102cu),
                    MEM32(0x0267102cu + 4u), (double)delta);
            fflush(NULL);
        }
        return;
    }
}

/* DeltaTime producer-chain probe group. 0x0067e932 is included in the entry
 * match only as a call target; if it is never dispatched it produces no lines.
 * All counters and the two pending post-call captures are __thread. */
static void sample_dt_chain(X86Cpu* cpu, uint32_t target_vma) {
    static __thread unsigned long s_dtc_n = 0ul;
    static __thread unsigned long s_dtr_n = 0ul;
    static __thread unsigned long s_rawt_n = 0ul;
    static __thread int s_dtr_pending = 0;
    static __thread int s_dtr_sampled = 0;
    static __thread uint64_t s_dtr_start_us = 0ull;
    static __thread int s_rawt_pending = 0;
    static __thread int s_rawt_sampled = 0;
    static __thread uint32_t s_rawt_result_ptr = 0u;

    if (s_dtr_pending) {
        s_dtr_n++;
        if (s_dtr_sampled) {
            const uint64_t now_us = fence_now_us();
            fprintf(stderr,
                    "[dtr#%lu] now_us=%llu elapsed_us=%llu out_lo=0x%08x out_hi=0x%08x "
                    "epoch_lo=0x%08x epoch_hi=0x%08x\n",
                    s_dtr_n, (unsigned long long)now_us,
                    (unsigned long long)(now_us - s_dtr_start_us),
                    MEM32(0x01a75e40u), MEM32(0x01a75e40u + 4u),
                    MEM32(0x01cae760u), MEM32(0x01cae760u + 4u));
            fflush(NULL);
        }
        s_dtr_pending = 0;
    }

    if (s_rawt_pending) {
        s_rawt_n++;
        if (s_rawt_sampled) {
            fprintf(stderr,
                    "[rawt#%lu] now_us=%llu th=0x%lx ptr=0x%08x lo=0x%08x hi=0x%08x "
                    "fac0=0x%08x fac4=0x%08x\n",
                    s_rawt_n, (unsigned long long)fence_now_us(),
                    (unsigned long)pthread_self(), s_rawt_result_ptr,
                    loop_probe_word(s_rawt_result_ptr, 0u),
                    loop_probe_word(s_rawt_result_ptr, 4u),
                    MEM32(0x01a3d668u), MEM32(0x01a3d668u + 4u));
            fflush(NULL);
        }
        s_rawt_pending = 0;
    }

    if (target_vma == 0x0067c6b4u || target_vma == 0x0067e932u) {
        s_dtc_n++;
        if (s_dtc_n > 10ul && (s_dtc_n % 200ul) != 0ul) {
            if (target_vma == 0x0067c6b4u) {
                s_dtr_sampled = s_dtr_n < 10ul;
                s_dtr_start_us = fence_now_us();
                s_dtr_pending = 1;
            }
            return;
        }
        const uint32_t last_ptr = MEM32(0x01a3d58cu);
        const uint32_t factor_ptr = MEM32(0x01a3d668u);
        const int last_ok = last_ptr != 0u && last_ptr < 0x78000000u;
        const int factor_ok = factor_ptr != 0u && factor_ptr < 0x78000000u;
        fprintf(stderr,
                "[dtc#%lu] now_us=%llu th=0x%lx at=0x%08x a0=0x%08x a1=0x%08x "
                "a2=0x%08x a3=0x%08x out_lo=0x%08x out_hi=0x%08x "
                "epoch_lo=0x%08x epoch_hi=0x%08x lastptr=0x%08x last_lo=0x%08x last_hi=0x%08x "
                "facptr=0x%08x fac_lo=0x%08x fac_hi=0x%08x paused=0x%08x gate=0x%08x "
                "first=0x%08x fixed=0x%08x\n",
                s_dtc_n, (unsigned long long)fence_now_us(),
                (unsigned long)pthread_self(), target_vma,
                MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u),
                MEM32(cpu->esp + 12u), MEM32(cpu->esp + 16u),
                MEM32(0x01a75e40u), MEM32(0x01a75e40u + 4u),
                MEM32(0x01cae760u), MEM32(0x01cae760u + 4u),
                last_ptr, last_ok ? loop_probe_word(last_ptr, 0u) : 0u,
                last_ok ? loop_probe_word(last_ptr, 4u) : 0u,
                factor_ptr, factor_ok ? loop_probe_word(factor_ptr, 0u) : 0u,
                factor_ok ? loop_probe_word(factor_ptr, 4u) : 0u,
                MEM32(0x01a3d5f0u), MEM32(0x01a3d6a0u),
                MEM32(0x01cae770u), MEM32(0x01a3d5b4u));
        fflush(NULL);
        if (target_vma == 0x0067c6b4u) {
            s_dtr_sampled = s_dtr_n < 10ul;
            s_dtr_start_us = fence_now_us();
            s_dtr_pending = 1;
        }
        return;
    }
    if (target_vma == 0x0003f7f5u) {
        s_rawt_sampled = s_rawt_n < 8ul;
        s_rawt_result_ptr = MEM32(cpu->esp + 4u);
        s_rawt_pending = 1;
        return;
    }
}

/* P3 forced loading-screen close. g_bs_tick_count is the same counter that
 * emits [gate] tick= in recomp_runtime.c. The viewport is captured live from
 * the viewport tick / classifier; if those calls are gone by the target tick
 * the deterministic p2_lscreen address 0x0ae3f0c0 is used instead. */
extern volatile uint64_t g_bs_tick_count;

static void sample_force_close(X86Cpu* cpu, uint32_t target_vma) {
    static volatile uint32_t s_force_vp = 0u;
    static volatile int s_force_fired = 0;

    if (target_vma == 0x0137fa98u || target_vma == 0x00f87004u) {
        const uint32_t captured_vp = MEM32(cpu->esp + 4u);
        if (captured_vp != 0u)
            __atomic_store_n(&s_force_vp, captured_vp, __ATOMIC_RELAXED);
    }
    if (g_bs_tick_count < s_force_close_tick) return;
    if (__atomic_exchange_n(&s_force_fired, 1, __ATOMIC_ACQ_REL)) return;

    const uint32_t captured = __atomic_load_n(&s_force_vp, __ATOMIC_RELAXED);
    const uint32_t vp = captured ? captured : 0x0ae3f0c0u;
    const uint64_t end_addr = (uint64_t)vp + 0x148ull;
    const uint32_t vptr = MEM32(vp);
    if (vp < 0x01000000u || vp > 0x70000000u ||
        end_addr > (uint64_t)g_x86_arena.size || vptr == 0u) {
        fprintf(stderr,
                "[bs-force-close] tick=%lu vp=0x%08x skip invalid vptr=0x%08x end=0x%llx arenasize=0x%zx\n",
                (unsigned long)g_bs_tick_count, vp, vptr,
                (unsigned long long)end_addr, g_x86_arena.size);
        fflush(NULL);
        return;
    }

    MEM32(vp + 0x140u) = 1u;
    MEM32(vp + 0x144u) = 0u;
    MEM8(vp + 0x12cu) |= (uint8_t)0x48u;
    fprintf(stderr,
            "[bs-force-close] tick=%lu vp=0x%08x flags12c=0x%02x cd140=%u cd144=%u\n",
            (unsigned long)g_bs_tick_count, vp, (unsigned int)MEM8(vp + 0x12cu),
            MEM32(vp + 0x140u), MEM32(vp + 0x144u));
    fflush(NULL);
}

/* UI-construction probe group (P3-ui). BS_UI_PROBE=1 gates it; all counters are
 * __thread so sample ids cannot race across guest threads. First 6 entries plus
 * every 200th per target; the LoadPackage catch logs only its first entry.
 * The run ends on SIGALRM (no destructor/atexit flush), so every sampled line
 * carries its own running total n. */
static void ui_probe_print(const char* name, unsigned long n, X86Cpu* cpu) {
    fprintf(stderr,
            "[ui#%s#%lu] now_us=%llu th=0x%lx caller=0x%08x "
            "a0=0x%08x a1=0x%08x a2=0x%08x a3=0x%08x\n",
            name, n, (unsigned long long)fence_now_us(), (unsigned long)pthread_self(),
            MEM32(cpu->esp), MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u),
            MEM32(cpu->esp + 12u), MEM32(cpu->esp + 16u));
    fflush(NULL);
}

static void sample_ui_construction(X86Cpu* cpu, uint32_t target_vma) {
    static __thread unsigned long s_ui_uxmain_n = 0ul;
    static __thread unsigned long s_ui_uxnewgame_n = 0ul;
    static __thread unsigned long s_ui_gfxmovieplayer_n = 0ul;
    static __thread unsigned long s_ui_gfxinteraction_n = 0ul;
    static __thread unsigned long s_ui_loadmovie_n = 0ul;
    static __thread unsigned long s_ui_loadswfmovie_n = 0ul;
    static __thread unsigned long s_ui_pkgcatch_n = 0ul;
    static __thread unsigned long s_ui_fontlib_n = 0ul;

    const char* name;
    unsigned long* counter;
    int once = 0;
    switch (target_vma) {
    case 0x0102023au: name = "UXMainMenu";          counter = &s_ui_uxmain_n; break;
    case 0x01020516u: name = "UXNewGameScreen";     counter = &s_ui_uxnewgame_n; break;
    case 0x005da89cu: name = "UGFxMoviePlayer";     counter = &s_ui_gfxmovieplayer_n; break;
    case 0x005d3528u: name = "UGFxInteraction";     counter = &s_ui_gfxinteraction_n; break;
    case 0x005ca20cu: name = "LoadMovie";           counter = &s_ui_loadmovie_n; break;
    case 0x005c9c5cu: name = "LoadSwfMovie";        counter = &s_ui_loadswfmovie_n; break;
    case 0x0080feaeu: name = "LoadPackageCatch";    counter = &s_ui_pkgcatch_n; once = 1; break;
    case 0x005d4dceu: name = "FontLib";             counter = &s_ui_fontlib_n; break;
    default: return;
    }

    const unsigned long n = ++*counter;
    if (once ? (n != 1ul) : (n > 6ul && (n % 200ul) != 0ul)) return;
    ui_probe_print(name, n, cpu);
}

/* Entry-side correlations for BS_CONFIG_TOLERANT. Return values are logged at the
 * call site in thunk_bridge.c (cpu->eax right after orig returns); this only names the
 * calls whose EAX is reported and the guest caller that issued them. */
static void sample_config_entries(X86Cpu* cpu, uint32_t target_vma) {
    static unsigned long s_load_n = 0ul, s_lm_n = 0ul, s_swf_n = 0ul;
    const char* name = NULL;
    unsigned long* counter = NULL;
    switch (target_vma) {
    case 0x0080feaeu: name = "LoadPackage";   counter = &s_load_n; break;
    case 0x005ca20cu: name = "LoadMovie";     counter = &s_lm_n; break;
    case 0x005c9c5cu: name = "LoadSwfMovie";  counter = &s_swf_n; break;
    default: return;
    }
    const unsigned long n = ++*counter;
    if (n > 6ul) return;
    fprintf(stderr,
            "[bs-config] diag-%s n=%lu th=0x%lx caller=0x%08x a0=0x%08x a1=0x%08x\n",
            name, n, (unsigned long)pthread_self(), MEM32(cpu->esp),
            MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u));
    fflush(NULL);
}

/* GFx movie-player lifecycle probe group (BS_GFX_PROBE=1). One __thread
 * counter per watched entry; the n on every line is that address's running
 * total, so the SIGALRM end needs no destructor flush. First 8 entries and
 * every 200th thereafter are logged with the guest caller and stack args. */
static void gfx_life_probe_print(const char* name, unsigned long n, X86Cpu* cpu) {
    fprintf(stderr,
            "[gfqlife#%s#%lu] now_us=%llu th=0x%lx caller=0x%08x "
            "a0=0x%08x a1=0x%08x a2=0x%08x a3=0x%08x\n",
            name, n, (unsigned long long)fence_now_us(), (unsigned long)pthread_self(),
            MEM32(cpu->esp), MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u),
            MEM32(cpu->esp + 12u), MEM32(cpu->esp + 16u));
    fflush(NULL);
}

static void sample_gfx_lifecycle(X86Cpu* cpu, uint32_t target_vma) {
    static __thread unsigned long s_gfx_engine_tick_n = 0ul;
    static __thread unsigned long s_gfx_interaction_tick_n = 0ul;
    static __thread unsigned long s_gfx_viewport_tick_n = 0ul;
    static __thread unsigned long s_gfx_movie_init_n = 0ul;
    static __thread unsigned long s_gfx_movie_start_n = 0ul;
    static __thread unsigned long s_gfx_movie_advance_n = 0ul;
    static __thread unsigned long s_gfx_interaction_notify_n = 0ul;
    static __thread unsigned long s_gfx_class_register_n = 0ul;

    const char* name;
    unsigned long* counter;
    switch (target_vma) {
    case 0x005c8e86u: name = "FGFxEngineTick";      counter = &s_gfx_engine_tick_n; break;
    case 0x005d2feau: name = "UGFxInteractionTick"; counter = &s_gfx_interaction_tick_n; break;
    case 0x0137fa98u: name = "ViewportTick";        counter = &s_gfx_viewport_tick_n; break;
    case 0x005d5e60u: name = "MovieInit";           counter = &s_gfx_movie_init_n; break;
    case 0x005d6274u: name = "MovieStart";          counter = &s_gfx_movie_start_n; break;
    case 0x005d6a2eu: name = "MovieAdvanceTick";    counter = &s_gfx_movie_advance_n; break;
    case 0x005c30c4u: name = "InteractionNotify";   counter = &s_gfx_interaction_notify_n; break;
    case 0x005c2950u: name = "GFxClassRegister";    counter = &s_gfx_class_register_n; break;
    default: return;
    }
    const unsigned long n = ++*counter;
    if (n > 8ul && (n % 200ul) != 0ul) return;
    gfx_life_probe_print(name, n, cpu);
}

/* P4 UI-activation experiment (BS_NOTIFY_TICK=<tick>, one shot). Re-enter the guest at
 * UGFxInteraction::execNotifyGameSessionCreated (0x005c30c4) from the x86_call entry
 * boundary. ABI read from the lifted body:
 *   [ebp+8]    this (UGFxInteraction*)
 *   [ebp+0xc]  FFrame* -> FUN_005c3070 advances *(frame+0x18), tests *ptr == 'A'
 *   [ebp+0x10] RESULT_DECL (unused here; forwarded through the vtable+0xa4 tail jmp)
 * cpu->esp at x86_call entry already points at the return-address slot, so the prepared
 * frame is (ret=0xdead0001, this, FFrame*, result*) written 16 bytes below that slot.
 * FFrame+0x18 must point at a real zero byte in the arena: NULL makes FUN_005c3070
 * dereference address 1. Guest buffers come from bs_arena_alloc (not host statics). */
static void sample_notify_injection(X86Cpu* cpu, uint32_t target_vma) {
    static __thread uint32_t s_interaction = 0u;
    static __thread int s_in_injected_call = 0;
    static volatile int s_fired = 0;

    if (s_in_injected_call) return;

    /* UGFxInteraction::Tick entry: cdecl arg0 = this. */
    if (target_vma == 0x005d2feau) {
        const uint32_t candidate = MEM32(cpu->esp + 4u);
        if (candidate >= 0x1000u && (uint64_t)candidate + 0xa8u < (uint64_t)g_x86_arena.size)
            s_interaction = candidate;
        return;
    }
    if (__atomic_load_n(&s_fired, __ATOMIC_RELAXED)) return;
    if (g_bs_tick_count < s_notify_tick || s_interaction == 0u) return;
    if (__atomic_exchange_n(&s_fired, 1, __ATOMIC_ACQ_REL)) return;

    const uint32_t interaction = s_interaction;
    const uint32_t vtable = MEM32(interaction);
    if (vtable < 0x1000u || (uint64_t)vtable + 0xa8u >= (uint64_t)g_x86_arena.size) {
        fprintf(stderr, "[bs-notify] skip tick=%lu th=0x%lx interaction=0x%08x vtable=0x%08x invalid\n",
                (unsigned long)g_bs_tick_count, (unsigned long)pthread_self(), interaction, vtable);
        fflush(NULL);
        return;
    }
    const uint32_t virtual_fn = MEM32(vtable + 0xa4u);
    const uint32_t frame_esp = cpu->esp - 16u;
    if (frame_esp < 0x1000u || frame_esp > g_x86_arena.stack_top) {
        fprintf(stderr, "[bs-notify] skip tick=%lu th=0x%lx esp=0x%08x frame=0x%08x outside guest stack\n",
                (unsigned long)g_bs_tick_count, (unsigned long)pthread_self(), cpu->esp, frame_esp);
        fflush(NULL);
        return;
    }

    /* 64-byte fake FFrame + 64-byte result buffer, both zeroed arena memory. */
    const uint32_t buffer = bs_arena_alloc(128u);
    if (buffer == 0u || (uint64_t)buffer + 128u > (uint64_t)g_x86_arena.size) {
        fprintf(stderr, "[bs-notify] skip tick=%lu th=0x%lx arena_alloc(128)=0x%08x\n",
                (unsigned long)g_bs_tick_count, (unsigned long)pthread_self(), buffer);
        fflush(NULL);
        return;
    }
    for (uint32_t off = 0u; off < 128u; off += 4u) MEM32(buffer + off) = 0u;
    const uint32_t fake_fframe = buffer;
    const uint32_t result_buf = buffer + 0x40u;
    MEM32(fake_fframe + 0x18u) = result_buf; /* non-NULL Code pointer into zero bytes */

    MEM32(frame_esp)        = 0xdead0001u;  /* sentinel return */
    MEM32(frame_esp + 4u)   = interaction;
    MEM32(frame_esp + 8u)   = fake_fframe;
    MEM32(frame_esp + 12u)  = result_buf;

    const X86Cpu saved = *cpu;
    fprintf(stderr,
            "[bs-notify] before tick=%lu th=0x%lx interaction=0x%08x vt=0x%08x vt+a4=0x%08x "
            "frame=0x%08x fframe=0x%08x result=0x%08x esp=0x%08x->0x%08x\n",
            (unsigned long)g_bs_tick_count, (unsigned long)pthread_self(), interaction,
            vtable, virtual_fn, frame_esp, fake_fframe, result_buf, cpu->esp, frame_esp);
    fflush(NULL);

    cpu->esp = frame_esp;
    cpu->eip = 0u;
    s_in_injected_call = 1;
    x86_call(cpu, 0x005c30c4u);
    s_in_injected_call = 0;

    fprintf(stderr,
            "[bs-notify] after eax=0x%08x tick=%lu th=0x%lx esp=0x%08x vt_fn_result=0x%08x\n",
            (unsigned int)cpu->eax, (unsigned long)g_bs_tick_count,
            (unsigned long)pthread_self(), cpu->esp, MEM32(result_buf));
    fflush(NULL);
    *cpu = saved; /* transparent: restore guest ESP/regs/flags after the injected call */
}

/* P4 GFx-range census (BS_GFX_RANGE=1). For every x86_call whose target lies in
 * [0x005c7000, 0x005e2000], log the FIRST occurrence of each distinct target
 * (per guest thread; the seen array is __thread, cap 300, repeats silent) and a
 * running total every 1000th range call. No allocation, no destructor flush: the
 * run ends on SIGALRM, so every line carries its own running counters. */
static void sample_gfx_range(X86Cpu* cpu, uint32_t target_vma) {
    static __thread uint32_t s_seen[300];
    static __thread unsigned long s_distinct = 0ul;
    static __thread unsigned long s_total = 0ul;

    if (target_vma < 0x005c7000u || target_vma > 0x005e2000u) return;

    s_total++;
    if ((s_total % 1000ul) == 0ul) {
        fprintf(stderr, "[gfxrange] total=%lu distinct=%lu\n", s_total, s_distinct);
        fflush(NULL);
    }

    for (unsigned long i = 0ul; i < s_distinct; i++) {
        if (s_seen[i] == target_vma) return;  /* repeat: ignore silently */
    }
    if (s_distinct >= 300ul) return;         /* cap */

    s_seen[s_distinct++] = target_vma;
    fprintf(stderr,
            "[gfxrange] first n=%lu target=0x%08x caller=0x%08x a0=0x%08x a1=0x%08x\n",
            s_distinct, target_vma, MEM32(cpu->esp),
            MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u));
    fflush(NULL);
}

/* P4 draw-gate census (BS_DRAWGATE=1).
 * The per-frame Draw is if (*(int*)(iVar1+0x44) != 0) CALL [**(iVar1+0x34)+0x98];
 * the movie +0xe8 virtual is the empty 0x005da896. Ghidra confirms 0x005c8f59 is
 * INTERIOR to FUN_005c8e86 (005c8e86..005c903c), so we watch the real entry
 * 0x005c8e86, not the interior address. Every watched call reads the seven
 * offsets from a0 = MEM32(esp+4), guarded against the guest arena. */
static void drawgate_print(unsigned long n, uint32_t obj, uint32_t caller, int valid) {
    uint32_t f44 = 0u, f58 = 0u, f34 = 0u, f38 = 0u;
    uint32_t f4c = 0u, f54 = 0u, f50 = 0u;
    if (valid) {
        f44 = MEM32(obj + 0x44u);
        f58 = MEM32(obj + 0x58u);
        f34 = MEM32(obj + 0x34u);
        f38 = MEM32(obj + 0x38u);
        f4c = MEM32(obj + 0x4cu);
        f54 = MEM32(obj + 0x54u);
        f50 = MEM32(obj + 0x50u);
    }
    fprintf(stderr,
            "[bs-drawgate] n=%lu obj=0x%08x f44=0x%08x f58=0x%08x f34=0x%08x "
            "f38=0x%08x f4c=0x%08x f54=0x%08x f50=0x%08x caller=0x%08x\n",
            n, obj, f44, f58, f34, f38, f4c, f54, f50, caller);
    fflush(NULL);
}

static void sample_draw_gate(X86Cpu* cpu, uint32_t target_vma) {
    static __thread unsigned long s_drawgate_n = 0ul;
    static volatile int s_interaction_printed = 0;

    if (target_vma != 0x005da896u && target_vma != 0x005c8e86u &&
        target_vma != 0x005d2feau) return;

    const uint32_t caller = cpu->esp <= g_x86_arena.stack_top ? MEM32(cpu->esp) : 0u;
    const uint32_t obj = MEM32(cpu->esp + 4u);
    const int valid = obj >= 0x1000u && (uint64_t)obj + 0x5cu <= (uint64_t)g_x86_arena.size;

    /* Optional once-per-run interaction-object snapshot (same fields). */
    if (target_vma == 0x005d2feau) {
        if (valid && !__atomic_exchange_n(&s_interaction_printed, 1, __ATOMIC_ACQ_REL))
            drawgate_print(0ul, obj, caller, 1);
        return;
    }

    const unsigned long n = ++s_drawgate_n;
    if (n <= 6ul || (n % 200ul) == 0ul) drawgate_print(n, obj, caller, valid);
}

/* P5 one-shot forced Draw (BS_FORCE_DRAW=1). The movie +0x44 flag gates both
 * Draw calls (0x005c8f59 / 0x005c8ff8) and is 0 for the whole loading run. At
 * the movie +0xe8 no-op (0x005da896), a0 is the movie object; write 1u to +0x44
 * once if it is still 0. Ordered before the GFx-range census in the dispatcher
 * so any subsequent Draw-target call is visible to that census. */
static void sample_force_draw(X86Cpu* cpu, uint32_t target_vma) {
    static volatile int s_force_draw_fired = 0;
    if (target_vma != 0x005da896u) return;
    if (__atomic_load_n(&s_force_draw_fired, __ATOMIC_RELAXED)) return;

    const uint32_t movie = MEM32(cpu->esp + 4u);
    if (movie < 0x1000u || (uint64_t)movie + 0x48u > (uint64_t)g_x86_arena.size) return;
    const uint32_t before = MEM32(movie + 0x44u);
    if (before != 0u) return;
    if (__atomic_exchange_n(&s_force_draw_fired, 1, __ATOMIC_ACQ_REL)) return;

    MEM32(movie + 0x44u) = 1u;
    fprintf(stderr,
            "[bs-force-draw] tick=%lu movie=0x%08x f44 before=0x%08x after=0x%08x\n",
            (unsigned long)g_bs_tick_count, movie, before, MEM32(movie + 0x44u));
    fflush(NULL);
}

/* P5 v2 forced Draw (BS_FORCE_DRAW2=1). Correction to BS_FORCE_DRAW: the object
 * poked at the +0xe8 no-op (0x005da896) is [engine+0x58], but the Draw gate at
 * 0x005c8f59/0x005c8ff8 tests two DIFFERENT objects:
 *   loop 1: ESI = [[engine+0x124] + i*4], i < [engine+0x128]
 *   loop 2: ESI = [[engine+0x178] + i*4], i < [engine+0x17c]
 * with engine = a0 at the FGFxEngine::Tick entry 0x005c8e86. Poke +0x44 once. */
static int force_draw2_in_range(uint32_t p, uint64_t need) {
    return p >= 0x1000u && (uint64_t)p + need <= (uint64_t)g_x86_arena.size;
}

static void force_draw2_poke_loop(int loop, uint32_t count, uint32_t arr) {
    if (count == 0u || count > 64u) return;
    if (!force_draw2_in_range(arr, (uint64_t)count * 4u)) return;
    for (uint32_t i = 0u; i < count; i++) {
        const uint32_t obj = MEM32(arr + 4u * i);
        if (!force_draw2_in_range(obj, 0x48u)) continue;
        const uint32_t before = MEM32(obj + 0x44u);
        if (before != 0u) continue;
        MEM32(obj + 0x44u) = 1u;
        fprintf(stderr,
                "[bs-force-draw2] tick=%lu loop=%d i=%lu obj=0x%08x "
                "f44 before=0x%08x after=0x%08x\n",
                (unsigned long)g_bs_tick_count, loop, (unsigned long)i,
                obj, before, MEM32(obj + 0x44u));
        fflush(NULL);
    }
}

static int force_draw2_loop_has_target(int loop, uint32_t count, uint32_t arr) {
    if (count == 0u || count > 64u) return 0;
    if (!force_draw2_in_range(arr, (uint64_t)count * 4u)) return 0;
    for (uint32_t i = 0u; i < count; i++) {
        const uint32_t obj = MEM32(arr + 4u * i);
        if (!force_draw2_in_range(obj, 0x48u)) continue;
        if (MEM32(obj + 0x44u) == 0u) return 1;
    }
    return 0;
}

static void sample_force_draw2(X86Cpu* cpu, uint32_t target_vma) {
    static volatile int s_force_draw2_fired = 0;

    if (target_vma != 0x005c8e86u) return;
    if (__atomic_load_n(&s_force_draw2_fired, __ATOMIC_RELAXED)) return;

    const uint32_t engine = MEM32(cpu->esp + 4u);
    if (!force_draw2_in_range(engine, 0x180u)) return;
    const uint32_t n1 = MEM32(engine + 0x128u), arr1 = MEM32(engine + 0x124u);
    const uint32_t n2 = MEM32(engine + 0x17cu), arr2 = MEM32(engine + 0x178u);
    /* Wait until one array actually holds a zero-gated object before firing. */
    if (!force_draw2_loop_has_target(1, n1, arr1) &&
        !force_draw2_loop_has_target(2, n2, arr2)) return;
    if (__atomic_exchange_n(&s_force_draw2_fired, 1, __ATOMIC_ACQ_REL)) return;

    force_draw2_poke_loop(1, n1, arr1);
    force_draw2_poke_loop(2, n2, arr2);
}

/* P6 movie-registration probe (BS_MOVIEREG=1). Watches the only registration
 * site (0x005ca6fe), its caller (0x005d6274) and the two chain callers, plus the
 * two FGFxEngine movie-object arrays read by the per-frame Draw gates. All counters
 * are __thread; every line carries its own running n because the run ends on SIGALRM. */
static void movie_reg_print(const char* name, unsigned long n, X86Cpu* cpu) {
    fprintf(stderr,
            "[bs-moviereg#%s] n=%lu now_us=%llu th=0x%lx caller=0x%08x "
            "a0=0x%08x a1=0x%08x a2=0x%08x a3=0x%08x\n",
            name, n, (unsigned long long)fence_now_us(), (unsigned long)pthread_self(),
            cpu->esp <= g_x86_arena.stack_top ? MEM32(cpu->esp) : 0u,
            MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u),
            MEM32(cpu->esp + 12u), MEM32(cpu->esp + 16u));
    fflush(NULL);
}

static void movie_sets_print_elems(unsigned long n, int loop, uint32_t count, uint32_t arr) {
    if (count == 0u) return;
    const uint32_t shown = count > 8u ? 8u : count;   /* cap 8 elements per array */
    if (!force_draw2_in_range(arr, (uint64_t)shown * 4u)) return;
    for (uint32_t i = 0u; i < shown; i++) {
        const uint32_t obj = MEM32(arr + 4u * i);
        const int ok = force_draw2_in_range(obj, 0x48u);
        fprintf(stderr,
                "[bs-moviesets] n=%lu loop=%d i=%lu ptr=0x%08x %s f44=0x%08x\n",
                n, loop, (unsigned long)i, obj, ok ? "ok" : "BAD",
                ok ? MEM32(obj + 0x44u) : 0u);
        fflush(NULL);
    }
}

static void sample_movie_registration(X86Cpu* cpu, uint32_t target_vma) {
    static __thread unsigned long s_reg_n = 0ul;
    static __thread unsigned long s_setup_n = 0ul;
    static __thread unsigned long s_caller_f9_n = 0ul;
    static __thread unsigned long s_caller_12_n = 0ul;
    static __thread unsigned long s_tick_n = 0ul;

    switch (target_vma) {
    case 0x005ca6feu: {
        const unsigned long n = ++s_reg_n;
        if (n <= 8ul || (n % 200ul) == 0ul) movie_reg_print("005ca6fe", n, cpu);
        return;
    }
    case 0x005d6274u: {
        const unsigned long n = ++s_setup_n;
        if (n <= 8ul || (n % 200ul) == 0ul) movie_reg_print("005d6274", n, cpu);
        return;
    }
    case 0x00f9b7ceu: {
        const unsigned long n = ++s_caller_f9_n;
        if (n == 1ul) movie_reg_print("00f9b7ce", n, cpu);   /* once each */
        return;
    }
    case 0x0124a91cu: {
        const unsigned long n = ++s_caller_12_n;
        if (n == 1ul) movie_reg_print("0124a91c", n, cpu);   /* once each */
        return;
    }
    case 0x005c8e86u: {   /* FGFxEngine::Tick entry: engine = a0 = MEM32(esp+4) */
        const unsigned long n = ++s_tick_n;
        if (n != 1ul && (n % 200ul) != 0ul) return;
        const uint32_t engine = MEM32(cpu->esp + 4u);
        if (!force_draw2_in_range(engine, 0x180u)) {
            fprintf(stderr, "[bs-moviesets] n=%lu tick=%lu engine=0x%08x BAD\n",
                    n, (unsigned long)g_bs_tick_count, engine);
            fflush(NULL);
            return;
        }
        const uint32_t n1 = MEM32(engine + 0x128u), arr1 = MEM32(engine + 0x124u);
        const uint32_t n2 = MEM32(engine + 0x17cu), arr2 = MEM32(engine + 0x178u);
        fprintf(stderr,
                "[bs-moviesets] n=%lu tick=%lu engine=0x%08x "
                "n1=%lu arr1=0x%08x n2=%lu arr2=0x%08x\n",
                n, (unsigned long)g_bs_tick_count, engine,
                (unsigned long)n1, arr1, (unsigned long)n2, arr2);
        fflush(NULL);
        movie_sets_print_elems(n, 1, n1, arr1);
        movie_sets_print_elems(n, 2, n2, arr2);
        return;
    }
    default: return;
    }
}

/* P6 draw-call probe (BS_DRAWCALL=1). At the measured FGFxEngine movie Draw gate
 * the guest issues CALL dword ptr [ECX+0x98] at 0x005c8f79 (return 0x005c8f7e)
 * and a second at 0x005c9018 (return 0x005c901d). At every x86_call entry the
 * stack top is the guest return address: match +-8 of either return and log the
 * FIRST 12 hits with the indirect target VMA and the four stack arguments.
 * Wider fallback window [0x005c8f60,0x005c8fc0] catches displacement/aliasing;
 * the combined cap stays 12 lines. kind=P is the +-8 primary window, F fallback. */
static void sample_draw_calls(X86Cpu* cpu, uint32_t target_vma) {
    static unsigned long s_drawcall_n = 0ul;
    uint32_t ret;
    int primary, fallback;
    char kind;

    if (cpu->esp > g_x86_arena.stack_top) return;
    ret = MEM32(cpu->esp);
    primary = (ret >= 0x005c8f7eu - 8u && ret <= 0x005c8f7eu + 8u) ||
              (ret >= 0x005c901du - 8u && ret <= 0x005c901du + 8u);
    fallback = (ret >= 0x005c8f60u && ret <= 0x005c8fc0u);
    if (!primary && !fallback) return;

    s_drawcall_n++;
    if (s_drawcall_n > 12ul) return;
    kind = primary ? 'P' : 'F';
    fprintf(stderr,
            "[bs-drawcall] n=%lu kind=%c ret=0x%08x target_vma=0x%08x "
            "a0=0x%08x a1=0x%08x a2=0x%08x a3=0x%08x tick=%lu\n",
            s_drawcall_n, kind, ret, target_vma,
            MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u),
            MEM32(cpu->esp + 12u), MEM32(cpu->esp + 16u),
            (unsigned long)g_bs_tick_count);
    fflush(NULL);
}

/* P6 draw-flag probe (BS_DRAWFLAG=1 / BS_FORCE_VISIBLE=1). At every call to
 * 0x0072b2e2 the movie object is a0 = MEM32(esp+4). Ghidra shows the body
 * testing [a0+0x2460] & 0x100000 (visible/enabled flag); if that bit is clear
 * the Draw can be suppressed. Count calls per thread and log the first 8 plus
 * every 200th; BS_FORCE_VISIBLE=1 writes the bit once, atomically. */
static void sample_draw_flag(X86Cpu* cpu, uint32_t target_vma) {
    static __thread unsigned long s_drawflag_n = 0ul;
    static volatile int s_force_visible_fired = 0;
    const uint32_t visible_bit = 0x100000u;
    uint32_t obj, f2460, after;
    unsigned long n;
    int vis;

    if (target_vma != 0x0072b2e2u) return;
    n = ++s_drawflag_n;
    obj = MEM32(cpu->esp + 4u);
    if (!force_draw2_in_range(obj, 0x2464u)) return;
    f2460 = MEM32(obj + 0x2460u);
    vis = (f2460 & visible_bit) != 0u;

    if (s_drawflag && (n <= 8ul || (n % 200ul) == 0ul)) {
        fprintf(stderr,
                "[bs-drawflag] n=%lu obj=0x%08x f2460=0x%08x vis=%d tick=%lu\n",
                n, obj, f2460, vis, (unsigned long)g_bs_tick_count);
        fflush(NULL);
    }

    if (s_force_visible && !vis &&
        !__atomic_load_n(&s_force_visible_fired, __ATOMIC_RELAXED)) {
        if (__atomic_exchange_n(&s_force_visible_fired, 1, __ATOMIC_ACQ_REL)) return;
        after = f2460 | visible_bit;
        MEM32(obj + 0x2460u) = after;
        fprintf(stderr,
                "[bs-force-visible] obj=0x%08x before=0x%08x after=0x%08x\n",
                obj, f2460, after);
        fflush(NULL);
    }
}


/* P7 render-chain probe (BS_RENDER_PROBE=1). Counts calls to the eight targets
 * measured by Ghidra on the Scaleform->UE3 geometry path:
 *   GFxCharacter::Display, GRenderer::BeginFrame, the two GFxShapeBase::Tessellate
 *   bodies, the two FGFxRendererImpl::SetUIRenderElementStore bodies and the two
 *   renderer virtual thunks. Per-thread counters select the first 6 calls and
 *   every 200th; each line carries both the per-thread running count (n) and a
 *   cross-thread atomic running total (total). */
static void sample_render_probe(X86Cpu* cpu, uint32_t target_vma) {
    static const uint32_t k_targets[8] = {
        0x006ecf06u, /* 0 GFxCharacter::Display */
        0x005ec552u, /* 1 GRenderer::BeginFrame */
        0x0074321au, /* 2 GFxShapeBase::Tessellate A */
        0x00744290u, /* 3 GFxShapeBase::Tessellate B */
        0x005eba8bu, /* 4 SetUIRenderElementStore A */
        0x005ebe78u, /* 5 SetUIRenderElementStore B */
        0x013f09dau, /* 6 renderer virtual thunk A */
        0x013f09e0u  /* 7 renderer virtual thunk B */
    };
    static const char* const k_names[8] = {
        "GFxCharacterDisplay", "GRendererBeginFrame",
        "GFxShapeTessellateA", "GFxShapeTessellateB",
        "SetUIRenderStoreA",   "SetUIRenderStoreB",
        "RendererThunkDA",     "RendererThunkE0"
    };
    static __thread unsigned long s_thread_n[8];
    static volatile uint64_t s_total[8];
    unsigned long n;
    uint64_t total;
    int i;

    for (i = 0; i < 8; ++i) {
        if (target_vma == k_targets[i]) break;
    }
    if (i == 8) return;

    n = ++s_thread_n[i];
    total = (uint64_t)__atomic_fetch_add(&s_total[i], 1, __ATOMIC_RELAXED) + 1ull;
    if (n > 6ul && (n % 200ul) != 0ul) return;

    fprintf(stderr,
            "[bs-render] %s target=0x%08x n=%lu total=%llu th=0x%lx "
            "caller=0x%08x a0=0x%08x a1=0x%08x a2=0x%08x tick=%lu\n",
            k_names[i], target_vma, n, (unsigned long long)total,
            (unsigned long)pthread_self(), MEM32(cpu->esp),
            MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u), MEM32(cpu->esp + 12u),
            (unsigned long)g_bs_tick_count);
    fflush(NULL);
}

/* P9 BS_GLWHO=1: guest callers of GL draw/begin/end import stubs. Nine 256-slot
 * linear-probed caller tables (one per stub), all counters relaxed atomics. */
#define BS_GLWHO_N 9
#define BS_GLWHO_SLOTS 256u
static void sample_glwho(X86Cpu* cpu, uint32_t vma) {
    static const uint32_t k[BS_GLWHO_N] = {0x013efb2eu,0x013efceau,0x013efd1au,0x013efd3eu,
        0x013efcf0u,0x013efd08u,0x013efd0eu,0x013efd14u,0x013efd20u};
    static struct { uint32_t c; unsigned long long n; } t[BS_GLWHO_N][BS_GLWHO_SLOTS];
    static unsigned long long tot[BS_GLWHO_N]; static unsigned long first[BS_GLWHO_N];
    unsigned long long n; uint32_t caller; unsigned p; int i;
    for (i = 0; i < BS_GLWHO_N && vma != k[i]; ++i) {}
    if (i == BS_GLWHO_N) return;
    caller = MEM32(cpu->esp);
    n = __atomic_fetch_add(&tot[i], 1ull, __ATOMIC_RELAXED) + 1ull;
    if (caller) for (p = 0; p < BS_GLWHO_SLOTS; ++p) {
        unsigned idx = (((caller * 2654435761u) >> 24u) + p) & (BS_GLWHO_SLOTS - 1u);
        uint32_t seen = __atomic_load_n(&t[i][idx].c, __ATOMIC_RELAXED);
        if (seen == caller) { __atomic_fetch_add(&t[i][idx].n, 1ull, __ATOMIC_RELAXED); break; }
        if (!seen && __atomic_compare_exchange_n(&t[i][idx].c, &seen, caller, 0,
                __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            __atomic_fetch_add(&t[i][idx].n, 1ull, __ATOMIC_RELAXED); break;
        }
    }
    if (__atomic_fetch_add(&first[i], 1ul, __ATOMIC_RELAXED) < 20ul) {
        fprintf(stderr, "[bs-glwho] first stub=0x%08x caller=0x%08x tick=%lu n=%lu\n",
                vma, caller, (unsigned long)g_bs_tick_count, (unsigned long)n);
        fflush(NULL);
    }
    if ((n % 1000ull) == 0ull) {
        uint32_t top = 0u; unsigned long long topn = 0ull;
        for (p = 0; p < BS_GLWHO_SLOTS; ++p) {
            unsigned long long c = __atomic_load_n(&t[i][p].n, __ATOMIC_RELAXED);
            if (c > topn) { topn = c; top = __atomic_load_n(&t[i][p].c, __ATOMIC_RELAXED); }
        }
        fprintf(stderr, "[bs-glwho] stub=0x%08x n=%lu top_caller=0x%08x top_n=%lu\n",
                vma, (unsigned long)n, top, (unsigned long)topn);
        fflush(NULL);
    }
}

/* P11 BS_DISPLIST=1: is the Scaleform display list populated? 0x006f144e is
 * GFxDisplayList::DisplayEntry::SetCharacter(GFxCharacter*), so a1 = MEM32(esp+8)
 * is the character pointer; a non-null a1 means an entry really got a character.
 * 0x006f133c is GFxDisplayList::FindDisplayIndex(int). Per-target counts are
 * relaxed atomics; the first eight calls overall are logged. The one-shot vtable
 * snapshot fires on the first x86_call at the first tick >= 60. */
static void sample_displist(X86Cpu* cpu, uint32_t target_vma) {
    static const uint32_t k_targets[2] = {0x006f144eu, 0x006f133cu};
    static const char* const k_names[2] = {"SetCharacter", "FindDisplayIndex"};
    static volatile uint64_t s_count[2];
    static volatile unsigned long s_first = 0ul;
    static volatile int s_vtable_printed = 0;
    int i;

    if (target_vma != k_targets[0] && target_vma != k_targets[1]) {
        if (g_bs_tick_count >= 60ull &&
            !__atomic_load_n(&s_vtable_printed, __ATOMIC_RELAXED) &&
            !__atomic_exchange_n(&s_vtable_printed, 1, __ATOMIC_ACQ_REL)) {
            static const uint32_t k_addr[4] = {
                0x01b06070u, 0x01b06160u, 0x026625e0u, 0x01b00a88u
            };
            uint32_t v[4] = {0u, 0u, 0u, 0u};
            for (i = 0; i < 4; ++i)
                if (k_addr[i] >= 0x1000u &&
                    (uint64_t)k_addr[i] + 4u <= (uint64_t)g_x86_arena.size)
                    v[i] = MEM32(k_addr[i]);
            fprintf(stderr,
                    "[bs-vtable] 01b06070=0x%08x 01b06160=0x%08x "
                    "026625e0=0x%08x 01b00a88=0x%08x\n",
                    v[0], v[1], v[2], v[3]);
            fflush(NULL);
        }
        return;
    }

    i = (target_vma == k_targets[0]) ? 0 : 1;
    const unsigned long long n =
        __atomic_fetch_add(&s_count[i], 1ull, __ATOMIC_RELAXED) + 1ull;
    if (__atomic_fetch_add(&s_first, 1ul, __ATOMIC_RELAXED) < 8ul) {
        const uint32_t caller =
            cpu->esp <= g_x86_arena.stack_top ? MEM32(cpu->esp) : 0u;
        fprintf(stderr,
                "[bs-displist] tgt=%s n=%lu caller=0x%08x a0=0x%08x a1=0x%08x tick=%lu\n",
                k_names[i], (unsigned long)n, caller,
                MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u),
                (unsigned long)g_bs_tick_count);
        fflush(NULL);
    }
}

/* P14 BS_MOVIEDEF=1: LoadMovie/LoadSwfMovie returns, movie-root state and cache. */
static uint32_t md_rd(uint32_t p){const volatile uint32_t*w=(const volatile uint32_t*)MEMPTR(p);return w?(uint32_t)*w:0u;}
static void sample_moviedef(X86Cpu* cpu,uint32_t target_vma){
    static volatile uint32_t s_M=0u; static const uint32_t kt[4]={60u,120u,240u,480u};
    static int si=0,cache_done=0;
    static __thread struct{uint32_t esp,tgt,tick;int fn;} pend[4]; static __thread int pn=0;
    const unsigned long tick=(unsigned long)g_bs_tick_count;
    for(int i=0;i<pn;i++) if(pend[i].fn>=0&&cpu->esp==pend[i].esp&&target_vma!=pend[i].tgt){
        fprintf(stderr,"[bs-movie] fn=%s ret=0x%08x esp=0x%08x tick=%lu\n",
                pend[i].fn?"LoadSwfMovie":"LoadMovie",(unsigned)cpu->eax,pend[i].esp,(unsigned long)pend[i].tick);
        fflush(NULL); if(!pend[i].fn) s_M=cpu->eax; pend[i].fn=-1;
    }
    if(target_vma==0x005ca20cu||target_vma==0x005c9c5cu){
        int slot=-1; for(int i=0;i<pn;i++) if(pend[i].fn<0){slot=i;break;}
        if(slot<0&&pn<4)slot=pn++;
        if(slot>=0){pend[slot].esp=cpu->esp;pend[slot].tgt=target_vma;pend[slot].tick=(uint32_t)tick;
                    pend[slot].fn=(target_vma==0x005ca20cu)?0:1;}
    }
    if(si<4&&tick>=kt[si]){
        const uint32_t M=s_M,def=md_rd(M+0x30u),root=md_rd(M+0x34u);
        fprintf(stderr,"[bs-movie] tick=%lu M=0x%08x def=0x%08x root=0x%08x cur=%u dl_entries=0x%08x dl_count=%u defImpl=0x%08x\n",
                tick,M,def,root,md_rd(root+0xd8u),md_rd(root+0xc4u),md_rd(root+0xc8u),md_rd(root+0x1bcu));
        fflush(NULL);si++;
    }
    if(!cache_done&&tick>=120ul){
        cache_done=1;const uint32_t e=md_rd(0x01a3d5a4u),eng=md_rd(e),arr=eng+0x334u;
        fprintf(stderr,"[bs-movie] cache n=%u entry0_def=0x%08x entry1_def=0x%08x entry2_def=0x%08x entry3_def=0x%08x\n",
                md_rd(eng+0x338u),md_rd(arr+0xcu),md_rd(arr+0x1cu),md_rd(arr+0x2cu),md_rd(arr+0x3cu));
        fflush(NULL);
    }
}

/* P15: cur=[S+0xd8] def=[S+0xb8] frames=[def+0x18] dlcnt=[S+0xc8], arena-guarded. */
static unsigned long long s_gotoframe_n = 0ull, s_goto_setchar_n = 0ull;
static void sample_goto_frame(X86Cpu* cpu, uint32_t target_vma) {
    unsigned long long n, sc; uint32_t S, cur, def, frames, dlcnt;
    if (target_vma == 0x006f144eu) { __atomic_fetch_add(&s_goto_setchar_n, 1ull, __ATOMIC_RELAXED); return; }
    if (target_vma != 0x0074c77au) return;
    n = __atomic_fetch_add(&s_gotoframe_n, 1ull, __ATOMIC_RELAXED) + 1ull;
    S = cpu->esp >= 0x1000u && (uint64_t)cpu->esp + 8u <= (uint64_t)g_x86_arena.size ? MEM32(cpu->esp + 4u) : 0u;
    cur = S >= 0x1000u && (uint64_t)S + 0xdcu <= (uint64_t)g_x86_arena.size ? MEM32(S + 0xd8u) : 0u;
    def = S >= 0x1000u && (uint64_t)S + 0xbcu <= (uint64_t)g_x86_arena.size ? MEM32(S + 0xb8u) : 0u;
    frames = def >= 0x1000u && (uint64_t)def + 0x1cu <= (uint64_t)g_x86_arena.size ? MEM32(def + 0x18u) : 0u;
    dlcnt = S >= 0x1000u && (uint64_t)S + 0xccu <= (uint64_t)g_x86_arena.size ? MEM32(S + 0xc8u) : 0u;
    if (n <= 12ull || (n % 200ull) == 0ull) {
        fprintf(stderr, "[bs-goto] n=%lu tick=%lu S=0x%08x cur=%u frames=%u dlcnt=%u def=0x%08x\n", (unsigned long)n, (unsigned long)g_bs_tick_count, S, (unsigned int)cur, (unsigned int)frames, (unsigned int)dlcnt, def);
        fflush(NULL);
    }
    if ((n % 1000ull) == 0ull) {
        sc = __atomic_load_n(&s_goto_setchar_n, __ATOMIC_RELAXED);
        fprintf(stderr, "[bs-goto-sc] n=%lu setchar=%lu tick=%lu\n", (unsigned long)n, (unsigned long)sc, (unsigned long)g_bs_tick_count);
        fflush(NULL);
    }
}

/* P16 BS_DLISTPOP=1: exact x86_call census for the SetCharacter thunk chain
 * (0x013f28e8 / 0x013f28ee -> 0x006f067c -> 0x0074b4f0 -> 0x006f144e), the
 * GotoFrame reference 0x0074c77a, FindDisplayIndex 0x006f133c, and the three
 * GL draw wrappers (0x000a3fa6 / 0x000a43d2 / 0x000a40ba). All counters are
 * relaxed atomics; the alarm handler dumps exact final counts before chaining
 * to the runner's SIGALRM trap handler. No other probe emits in this mode. */
enum { BS_DLISTPOP_N = 10 };
static const uint32_t s_dlistpop_targets[BS_DLISTPOP_N] = {
    0x013f28e8u, 0x013f28eeu, 0x006f067cu, 0x0074b4f0u, 0x0074c77au,
    0x006f144eu, 0x006f133cu, 0x000a3fa6u, 0x000a43d2u, 0x000a40bau
};
static volatile unsigned long long s_dlistpop_count[BS_DLISTPOP_N];
static volatile unsigned long long s_dlistpop_total = 0ull;
static volatile int s_dlistpop_alarm_installed = 0;
static struct sigaction s_dlistpop_prev_alarm;

static char* bs_dlistpop_str(char* p, const char* s) {
    while (*s) *p++ = *s++;
    return p;
}
static char* bs_dlistpop_u64(char* p, unsigned long long v) {
    char tmp[24]; int n = 0;
    if (!v) tmp[n++] = '0';
    while (v) { tmp[n++] = (char)('0' + (unsigned)(v % 10ull)); v /= 10ull; }
    while (n) *p++ = tmp[--n];
    return p;
}
static char* bs_dlistpop_hex32(char* p, uint32_t v) {
    static const char digits[] = "0123456789abcdef";
    int shift;
    *p++ = '0'; *p++ = 'x';
    for (shift = 28; shift >= 0; shift -= 4) *p++ = digits[(v >> shift) & 15u];
    return p;
}
static void bs_dlistpop_alarm(int sig, siginfo_t* info, void* ctx) {
    char buf[2048]; char* p = buf; int i;
    p = bs_dlistpop_str(p, "[bs-dlist] FINAL overall=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_dlistpop_total, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " tick=");
    p = bs_dlistpop_u64(p, (unsigned long long)g_bs_tick_count);
    *p++ = '\n';
    for (i = 0; i < BS_DLISTPOP_N; ++i) {
        const uint32_t vma = s_dlistpop_targets[i];
        p = bs_dlistpop_str(p, "[bs-dlist] FINAL tgt=");
        p = bs_dlistpop_hex32(p, vma);
        p = bs_dlistpop_str(p, " n=");
        p = bs_dlistpop_u64(p, __atomic_load_n(&s_dlistpop_count[i], __ATOMIC_RELAXED));
        p = bs_dlistpop_str(p, " tick=");
        p = bs_dlistpop_u64(p, (unsigned long long)g_bs_tick_count);
        *p++ = '\n';
    }
    (void)!write(2, buf, (size_t)(p - buf));
    if (s_dlistpop_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_dlistpop_prev_alarm.sa_sigaction) {
            s_dlistpop_prev_alarm.sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (s_dlistpop_prev_alarm.sa_handler == SIG_IGN) {
        return;
    }
    _exit(128 + sig);
}
static void sample_dlistpop(uint32_t target_vma) {
    int idx = -1, i;
    unsigned long long n, total;
    for (i = 0; i < BS_DLISTPOP_N; ++i)
        if (target_vma == s_dlistpop_targets[i]) { idx = i; break; }
    if (idx < 0) return;
    n = __atomic_fetch_add(&s_dlistpop_count[idx], 1ull, __ATOMIC_RELAXED) + 1ull;
    total = __atomic_fetch_add(&s_dlistpop_total, 1ull, __ATOMIC_RELAXED) + 1ull;
    if ((n % 200ull) == 0ull) {
        fprintf(stderr, "[bs-dlist] tgt=0x%08x n=%lu tick=%lu\n",
                target_vma, (unsigned long)n, (unsigned long)g_bs_tick_count);
        fflush(stderr);
    }
    if ((total % 1000ull) == 0ull) {
        fprintf(stderr, "[bs-dlist] TOTAL n=%lu tick=%lu\n",
                (unsigned long)total, (unsigned long)g_bs_tick_count);
        fflush(stderr);
    }
    if (!__atomic_exchange_n(&s_dlistpop_alarm_installed, 1, __ATOMIC_ACQ_REL)) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = bs_dlistpop_alarm;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGALRM, &sa, &s_dlistpop_prev_alarm);
    }
}

/* P17 BS_DISPLAYWALK=1: exact x86_call census for the per-frame display walk:
 * sprite Display 0x0074ca8c, list walker 0x006f0fb6, base/character Display
 * 0x006ecf06 / 0x006ed29c / 0x006e2de6 / 0x00768b98, tessellation
 * 0x0074321a / 0x00744290. First 8 sprite entries log S / [S+0x28] flags.
 * The alarm handler dumps FINAL counts before chaining to the trap handler. */
enum { BS_DISPLAYWALK_N = 8 };
static const uint32_t s_displaywalk_targets[BS_DISPLAYWALK_N] = {
    0x0074ca8cu, 0x006f0fb6u, 0x006ecf06u, 0x006ed29cu,
    0x006e2de6u, 0x00768b98u, 0x0074321au, 0x00744290u
};
static volatile unsigned long long s_displaywalk_count[BS_DISPLAYWALK_N];
static volatile unsigned long long s_displaywalk_total = 0ull;
static volatile unsigned long s_displaywalk_sprite_n = 0ul;
static volatile int s_displaywalk_alarm_installed = 0;
static struct sigaction s_displaywalk_prev_alarm;

static void bs_displaywalk_alarm(int sig, siginfo_t* info, void* ctx) {
    char buf[2048]; char* p = buf;
    p = bs_dlistpop_str(p, "[bs-walk] FINAL overall=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_displaywalk_total, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " tick=");
    p = bs_dlistpop_u64(p, (unsigned long long)g_bs_tick_count);
    *p++ = '\n';
    for (int i = 0; i < BS_DISPLAYWALK_N; ++i) {
        p = bs_dlistpop_str(p, "[bs-walk] FINAL tgt=0x");
        p = bs_dlistpop_hex32(p, s_displaywalk_targets[i]);
        p = bs_dlistpop_str(p, " n=");
        p = bs_dlistpop_u64(p, __atomic_load_n(&s_displaywalk_count[i], __ATOMIC_RELAXED));
        p = bs_dlistpop_str(p, " tick=");
        p = bs_dlistpop_u64(p, (unsigned long long)g_bs_tick_count);
        *p++ = '\n';
    }
    (void)!write(2, buf, (size_t)(p - buf));
    if (s_displaywalk_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_displaywalk_prev_alarm.sa_sigaction) {
            s_displaywalk_prev_alarm.sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (s_displaywalk_prev_alarm.sa_handler == SIG_IGN) {
        return;
    }
    _exit(128 + sig);
}
static void sample_displaywalk(X86Cpu* cpu, uint32_t target_vma) {
    int idx = -1;
    for (int i = 0; i < BS_DISPLAYWALK_N; ++i)
        if (target_vma == s_displaywalk_targets[i]) { idx = i; break; }
    if (idx < 0) return;
    unsigned long long n =
        __atomic_fetch_add(&s_displaywalk_count[idx], 1ull, __ATOMIC_RELAXED) + 1ull;
    unsigned long long total =
        __atomic_fetch_add(&s_displaywalk_total, 1ull, __ATOMIC_RELAXED) + 1ull;
    if ((n % 200ull) == 0ull) {
        fprintf(stderr, "[bs-walk] tgt=0x%08x n=%lu tick=%lu\n",
                target_vma, (unsigned long)n, (unsigned long)g_bs_tick_count);
        fflush(stderr);
    }
    if ((total % 1000ull) == 0ull) {
        fprintf(stderr, "[bs-walk] TOTAL n=%lu tick=%lu\n",
                (unsigned long)total, (unsigned long)g_bs_tick_count);
        fflush(stderr);
    }
    if (idx == 0) {
        unsigned long sn = __atomic_fetch_add(&s_displaywalk_sprite_n, 1ul, __ATOMIC_RELAXED) + 1ul;
        if (sn <= 8ul) {
            uint32_t S = cpu->esp >= 0x1000u &&
                         (uint64_t)cpu->esp + 8u <= (uint64_t)g_x86_arena.size
                       ? MEM32(cpu->esp + 4u) : 0u;
            uint32_t flags = S >= 0x1000u &&
                             (uint64_t)S + 0x2cu <= (uint64_t)g_x86_arena.size
                           ? MEM32(S + 0x28u) : 0u;
            fprintf(stderr, "[bs-walk] 74ca8c S=0x%08x flags=0x%08x tick=%lu\n",
                    S, flags, (unsigned long)g_bs_tick_count);
            fflush(stderr);
        }
    }
    if (!__atomic_exchange_n(&s_displaywalk_alarm_installed, 1, __ATOMIC_ACQ_REL)) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = bs_displaywalk_alarm;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGALRM, &sa, &s_displaywalk_prev_alarm);
    }
}

/* P18 BS_DLCLASS=1: read the live GFxDisplayList GArray at the 0x006f0fb6
 * walker entry. Args are (list, ctx): list=[esp+4], ctx=[esp+8]. The GArray
 * holds entries=[list+0], count=[list+4]; DisplayEntry records have stride
 * 0x7c and the GFxCharacter* at +0, whose first word is the vtable. Sample the
 * first 3 calls and then every 500th, at most once per second of wall time,
 * and never more than 16 entries. The SIGALRM handler dumps the vtable
 * histogram before chaining to the runner's trap handler. */
enum { BS_DLCLASS_VT_MAX = 32, BS_DLCLASS_MAX_ENTRIES = 16,
       BS_DLCLASS_STRIDE = 0x7cu, BS_DLCLASS_PERIOD_CALL = 500u };
static volatile uint32_t s_dlclass_vt[BS_DLCLASS_VT_MAX];
static volatile unsigned long long s_dlclass_vt_count[BS_DLCLASS_VT_MAX];
static volatile unsigned long long s_dlclass_walk_n = 0ull;
static volatile uint64_t s_dlclass_last_ns = 0ull;
static volatile int s_dlclass_alarm_installed = 0;
static struct sigaction s_dlclass_prev_alarm;

static int dlclass_plausible(uint32_t p) {
    return p >= 0x1000u && (uint64_t)p + 4u <= (uint64_t)g_x86_arena.size;
}
static uint32_t dlclass_rd(uint32_t p) {
    return dlclass_plausible(p) ? MEM32(p) : 0u;
}
static uint64_t dlclass_now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0ull;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static void dlclass_hist_add(uint32_t vt) {
    int slot;
    if (vt == 0u) return; /* zero is not a class vtable */
    for (slot = 0; slot < BS_DLCLASS_VT_MAX; ++slot) {
        uint32_t seen = __atomic_load_n(&s_dlclass_vt[slot], __ATOMIC_RELAXED);
        if (seen == vt) {
            __atomic_fetch_add(&s_dlclass_vt_count[slot], 1ull, __ATOMIC_RELAXED);
            return;
        }
        if (seen == 0u &&
            __atomic_compare_exchange_n(&s_dlclass_vt[slot], &seen, vt, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            __atomic_fetch_add(&s_dlclass_vt_count[slot], 1ull, __ATOMIC_RELAXED);
            return;
        }
    }
}
static void bs_dlclass_alarm(int sig, siginfo_t* info, void* ctx) {
    char buf[2048]; char* p = buf; int slot;
    for (slot = 0; slot < BS_DLCLASS_VT_MAX; ++slot) {
        const uint32_t vt = __atomic_load_n(&s_dlclass_vt[slot], __ATOMIC_RELAXED);
        const unsigned long long cnt =
            __atomic_load_n(&s_dlclass_vt_count[slot], __ATOMIC_RELAXED);
        if (vt == 0u || cnt == 0ull) continue;
        p = bs_dlistpop_str(p, "[bs-dlclass] VT vtable=");
        p = bs_dlistpop_hex32(p, vt);
        p = bs_dlistpop_str(p, " n=");
        p = bs_dlistpop_u64(p, cnt);
        *p++ = '\n';
    }
    if (p != buf) (void)!write(2, buf, (size_t)(p - buf));
    if (s_dlclass_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_dlclass_prev_alarm.sa_sigaction) {
            s_dlclass_prev_alarm.sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (s_dlclass_prev_alarm.sa_handler == SIG_IGN) {
        return;
    }
    _exit(128 + sig);
}
static void sample_dlclass(X86Cpu* cpu, uint32_t target_vma) {
    static const uint32_t kWalkerVma = 0x006f0fb6u;
    unsigned long long walk_n;
    uint64_t now_ns, last_ns;
    uint32_t list, entries, count;
    int i, due;

    if (target_vma != kWalkerVma) return;
    walk_n = __atomic_fetch_add(&s_dlclass_walk_n, 1ull, __ATOMIC_RELAXED) + 1ull;
    now_ns = dlclass_now_ns();
    due = (walk_n <= 3ull);
    if (!due && (walk_n % (unsigned long long)BS_DLCLASS_PERIOD_CALL) == 0ull) {
        last_ns = __atomic_load_n(&s_dlclass_last_ns, __ATOMIC_RELAXED);
        if (now_ns && (!last_ns || now_ns - last_ns >= 1000000000ull)) due = 1;
    }
    if (!due) return;
    __atomic_store_n(&s_dlclass_last_ns, now_ns, __ATOMIC_RELAXED);
    if (!__atomic_exchange_n(&s_dlclass_alarm_installed, 1, __ATOMIC_ACQ_REL)) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = bs_dlclass_alarm;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGALRM, &sa, &s_dlclass_prev_alarm);
    }
    if (!dlclass_plausible(cpu->esp + 4u)) return;
    list = MEM32(cpu->esp + 4u);
    entries = dlclass_rd(list);
    count = dlclass_rd(list + 4u);
    fprintf(stderr, "[bs-dlclass] LIST tick=%lu count=%u entries=0x%08x ctx=0x%08x walks=%lu\n",
            (unsigned long)g_bs_tick_count, count, entries,
            dlclass_plausible(cpu->esp + 8u) ? MEM32(cpu->esp + 8u) : 0u,
            (unsigned long)walk_n);
    fflush(NULL);
    for (i = 0; i < BS_DLCLASS_MAX_ENTRIES && (uint32_t)i < count; ++i) {
        const uint32_t entry = entries + (uint32_t)i * (uint32_t)BS_DLCLASS_STRIDE;
        if (!dlclass_plausible(entry)) {
            fprintf(stderr, "[bs-dlclass] raw tick=%lu count=%u i=%d entry=0x%08x out-of-arena\n",
                    (unsigned long)g_bs_tick_count, count, i, entry);
            fflush(NULL);
            continue;
        }
        const uint32_t ch = MEM32(entry);
        if (dlclass_plausible(ch)) {
            const uint32_t vt = MEM32(ch);
            dlclass_hist_add(vt);
            fprintf(stderr, "[bs-dlclass] tick=%lu count=%u i=%d char=0x%08x vtable=0x%08x\n",
                    (unsigned long)g_bs_tick_count, count, i, ch, vt);
        } else {
            fprintf(stderr, "[bs-dlclass] raw tick=%lu count=%u i=%d entry=0x%08x "
                            "d0=0x%08x d1=0x%08x d2=0x%08x d3=0x%08x\n",
                    (unsigned long)g_bs_tick_count, count, i, entry,
                    MEM32(entry), MEM32(entry + 4u), MEM32(entry + 8u), MEM32(entry + 0xcu));
        }
        fflush(NULL);
    }
}

/* ---- P3 BS_CLIPCTOR=1: per-character vtable and [vtable+0x78] on the display walk ---
 * Static background (docs/p2-static-read.md): 0x01b06348 is the movie-clip character's
 * primary vtable and its +0x78 slot is GFxGenericCharacter::Display 0x006ed29c.
 *
 * Why the two ctors (0x006ebb18 / 0x006ebb5a) are NOT counted here: bs_diag_on_call
 * receives an x86_call target, and both ctors are entered by 'call' instructions *inside*
 * lifted functions (0x00758abd -> 0x006ebb5a, 0x006eda3b -> 0x006ebb18), never through
 * x86_call. A VMA test on them can therefore only ever read 0/0, which is a structural
 * zero, not a measurement -- so the hook was removed rather than reported. The ARMED line
 * says so once. Counting them would need an in-body hook in the lifted caller.
 *
 * Read-only: two MEM32 reads, no guest field is written and no guest function is called.
 * Unset path is one integer compare in bs_diag_on_call plus a zero flag here.
 *
 * The summary uses the file's SIGALRM pattern (bs_f3_alarm / bs_dlclass_alarm): install
 * lazily on the first hook, chained to the previously installed handler. The runner's
 * watchdog is alarm(5)/X86_ALARM, so the handler fires exactly once at end of run.
 */
enum { BS_CC_CHAR_CAP = 32, BS_CC_VT_MAX = 32, BS_CC_STRIDE = 0x7cu,
       BS_CC_WALK_MAX = 8192 };

static const uint32_t k_cc_vt348 = 0x01b06348u;
static const uint32_t k_cc_walker = 0x006f0fb6u;   /* same walker entry BS_DLCLASS keys on */

static unsigned long s_cc_chars = 0ul;             /* characters read so far */
static unsigned long s_cc_walk_clamped = 0ul;      /* walks that hit BS_CC_WALK_MAX */
static volatile uint32_t s_cc_vt[BS_CC_VT_MAX];
static volatile unsigned long long s_cc_vt_n[BS_CC_VT_MAX];
static volatile uint32_t s_cc_vt_slot[BS_CC_VT_MAX];
static volatile int s_cc_alarm_installed = 0;
static struct sigaction s_cc_prev_alarm;

static uint32_t cc_rd(uint32_t p) {
    return (p >= 0x1000u && (uint64_t)p + 4u <= (uint64_t)g_x86_arena.size) ? MEM32(p) : 0u;
}
static void cc_vt_add(uint32_t vt, uint32_t slot78) {
    int i;
    for (i = 0; i < BS_CC_VT_MAX; ++i) {
        uint32_t seen = __atomic_load_n(&s_cc_vt[i], __ATOMIC_RELAXED);
        if (seen == vt) {
            __atomic_fetch_add(&s_cc_vt_n[i], 1ull, __ATOMIC_RELAXED);
            return;
        }
        if (seen == 0u &&
            __atomic_compare_exchange_n(&s_cc_vt[i], &seen, vt, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            __atomic_store_n(&s_cc_vt_slot[i], slot78, __ATOMIC_RELAXED);
            __atomic_fetch_add(&s_cc_vt_n[i], 1ull, __ATOMIC_RELAXED);
            return;
        }
    }
}
/* SIGALRM handler. The install guard is per-group (s_cc_alarm_installed), not shared:
 * with a shared guard the second group to arm would find the flag already set, skip
 * installation, and so never install its own handler -- its summary would never print.
 * Per-group guards keep each group's handler (and its chain to the previous action) intact. */
static void bs_cc_alarm(int sig, siginfo_t* info, void* ctx) {
    int i;
    /* Printed unconditionally, before the VT rows: a truncated walk must be visible even
     * when no vtable was tallied, so the clamp gets its own line rather than riding one. */
    {
        char cb[48]; char* cp = cb;
        cp = bs_dlistpop_str(cp, "[cc#] CLAMPED n=");
        cp = bs_dlistpop_u64(cp, (unsigned long long)
                             __atomic_load_n(&s_cc_walk_clamped, __ATOMIC_RELAXED));
        *cp++ = '\n';
        (void)!write(2, cb, (size_t)(cp - cb));
    }
    for (i = 0; i < BS_CC_VT_MAX; ++i) {
        char vb[96]; char* q = vb;
        const uint32_t vt = __atomic_load_n(&s_cc_vt[i], __ATOMIC_RELAXED);
        const unsigned long long n = __atomic_load_n(&s_cc_vt_n[i], __ATOMIC_RELAXED);
        if (vt == 0u || n == 0ull) continue;
        q = bs_dlistpop_str(q, "[cc#] VT vtable=");
        q = bs_dlistpop_hex32(q, vt);
        q = bs_dlistpop_str(q, " n=");
        q = bs_dlistpop_u64(q, n);
        q = bs_dlistpop_str(q, " slot78=");
        q = bs_dlistpop_hex32(q, __atomic_load_n(&s_cc_vt_slot[i], __ATOMIC_RELAXED));
        /* Mark the class the static read named, so the report is readable without lookup. */
        if (vt == k_cc_vt348) q = bs_dlistpop_str(q, " clip=1");
        *q++ = '\n';
        (void)!write(2, vb, (size_t)(q - vb));
    }
    if (s_cc_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_cc_prev_alarm.sa_sigaction) {
            s_cc_prev_alarm.sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (s_cc_prev_alarm.sa_handler == SIG_IGN) {
        return;
    }
    _exit(128 + sig);
}
static void cc_ensure_alarm(void) {
    struct sigaction sa;
    if (__atomic_exchange_n(&s_cc_alarm_installed, 1, __ATOMIC_ACQ_REL)) return;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_cc_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_cc_prev_alarm);
}
static void sample_clipctor(X86Cpu* cpu, uint32_t target_vma) {
    unsigned long n;

    if (target_vma != k_cc_walker) return;

    /* Walk hook: same GArray shape BS_DLCLASS reads, (list=[esp+4], ctx=[esp+8]).
     * Sampled at walker entry (0x006f0fb6); the list can change later in the walk, so the
     * char/VT counts describe the list as it stood at entry, not what the walk rendered. */
    cc_ensure_alarm();
    {
        uint32_t list, entries, count, i;
        if (cpu->esp < 0x1000u || (uint64_t)cpu->esp + 8u > (uint64_t)g_x86_arena.size) return;
        list = MEM32(cpu->esp + 4u);
        entries = cc_rd(list);
        count = cc_rd(list + 4u);
        /* Bound the per-walker-entry scan so a corrupt/bogus count cannot stall the walk. */
        if (count > (uint32_t)BS_CC_WALK_MAX) {
            __atomic_fetch_add(&s_cc_walk_clamped, 1ul, __ATOMIC_RELAXED);
            count = (uint32_t)BS_CC_WALK_MAX;
        }
        for (i = 0; i < count; ++i) {
            uint32_t entry, ch, vt, slot78;
            entry = entries + i * (uint32_t)BS_CC_STRIDE;
            if (entries < 0x1000u || (uint64_t)entry + 4u > (uint64_t)g_x86_arena.size) break;
            ch = MEM32(entry);
            if (ch < 0x1000u || (uint64_t)ch + 4u > (uint64_t)g_x86_arena.size) continue;
            vt = MEM32(ch);
            slot78 = cc_rd(vt + 0x78u);
            cc_vt_add(vt, slot78);
            n = __atomic_fetch_add(&s_cc_chars, 1ul, __ATOMIC_RELAXED) + 1ul;
            if (n <= (unsigned long)BS_CC_CHAR_CAP) {
                fprintf(stderr, "[cc#] char vtable=0x%08x slot78=0x%08x tick=%llu\n",
                        vt, slot78, (unsigned long long)g_bs_tick_count);
                fflush(stderr);
            }
        }
    }
}

/* ---- P8 BS_FLOWPROBE=1: does anything call PlayFlow at boot? -----------------------
 * P6 left the screen-flow machinery self-filling but never shown to be invoked at boot;
 * P7 proved the lifted bodies faithful, so a zero here is an engine fact -- provided the
 * probe proves itself live and validates the array it reads. That is what this group does:
 * the first three x86_call targets are printed whatever they are (liveness), and the Add
 * hook validates the TArray triple before trusting it.
 *
 * Site map (all caller-side return addresses, since bs_diag_on_call sees x86_call targets):
 *   TArray::Add  import stub  0x014020fe, append's ret 0x01193cca  -> read the triple
 *   pusher                    0x01193ca6, caller's ret 0x0113e3a8
 *   handler (POSITIVE CONTROL) 0x01192688 -- runs iff the flow's node activates
 *   PlayFlow                  0x0118f98a, rets 0x01134ea9/0x01134ee6/0x0119291f
 * The dispatch 0x01193cf1 is indirect, so it appears as a handler hit, never its own target.
 *
 * Read-only: one fp_rd(cpu->esp) on every armed call (liveness), four MEM32 reads on
 * the Add path. No guest field is written
 * and no guest function is called; every pointer is bounds-checked against the arena first.
 *
 * Unset path: one integer compare in bs_diag_on_call, then this function's first test.
 */
struct bs_fp_state {
    unsigned long live_n;      /* x86_calls seen while armed (liveness) */
    unsigned long add_n;
    unsigned long handler_n;
    unsigned long playflow_n;
    unsigned long pusher_n;
    uint32_t last_arr, last_data;
    unsigned long last_num, last_max;
    int last_valid;
    int have_last;
};
static struct bs_fp_state s_fp;
static volatile int s_fp_alarm_installed = 0;
static struct sigaction s_fp_prev_alarm;

static const uint32_t k_fp_add_target     = 0x014020feu;
static const uint32_t k_fp_add_ret        = 0x01193ccau;
static const uint32_t k_fp_handler_target = 0x01192688u;
static const uint32_t k_fp_playflow       = 0x0118f98au;
static const uint32_t k_fp_pusher         = 0x01193ca6u;

enum { BS_FP_LIVE_CAP = 3, BS_FP_ADD_CAP = 16, BS_FP_SITE_CAP = 8,
       BS_FP_MAX_MAX = 4096u };

/* Arena-bounded dword read: 0 when the pointer is outside the arena. */
static uint32_t fp_rd(uint32_t p) {
    return (p >= 0x1000u && (uint64_t)p + 4u <= (uint64_t)g_x86_arena.size) ? MEM32(p) : 0u;
}
static void bs_fp_summary(void) {
    char buf[256]; char* p = buf;
    p = bs_dlistpop_str(p, "[fp#] TOTAL add=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_fp.add_n);
    p = bs_dlistpop_str(p, " handler=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_fp.handler_n);
    p = bs_dlistpop_str(p, " playflow=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_fp.playflow_n);
    p = bs_dlistpop_str(p, " pusher=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_fp.pusher_n);
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
    if (s_fp.have_last) {
        p = buf;
        p = bs_dlistpop_str(p, "[fp#] LAST arr=");
        p = bs_dlistpop_hex32(p, s_fp.last_arr);
        p = bs_dlistpop_str(p, " data=");
        p = bs_dlistpop_hex32(p, s_fp.last_data);
        p = bs_dlistpop_str(p, " num=");
        p = bs_dlistpop_u64(p, (unsigned long long)s_fp.last_num);
        p = bs_dlistpop_str(p, " max=");
        p = bs_dlistpop_u64(p, (unsigned long long)s_fp.last_max);
        p = bs_dlistpop_str(p, " valid=");
        p = bs_dlistpop_u64(p, (unsigned long long)(unsigned)s_fp.last_valid);
        *p++ = '\n';
        (void)!write(2, buf, (size_t)(p - buf));
    }
}
/* Per-group install guard, for the same reason as bs_cc_alarm: a shared guard would let
 * the second group to arm skip installation and never print its own summary. */
static void bs_fp_alarm(int sig, siginfo_t* info, void* ctx) {
    bs_fp_summary();
    if (s_fp_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_fp_prev_alarm.sa_sigaction) {
            s_fp_prev_alarm.sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (s_fp_prev_alarm.sa_handler == SIG_IGN) {
        return;
    }
    _exit(128 + sig);
}
static void fp_ensure_alarm(void) {
    struct sigaction sa;
    if (__atomic_exchange_n(&s_fp_alarm_installed, 1, __ATOMIC_ACQ_REL)) return;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_fp_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_fp_prev_alarm);
}

/* TArray validation, exactly as the brief specifies:
 *   valid = data in [base, base+size) && num <= max && max <= 4096
 *           && (num == 0 || MEM32(data) in [0x1a00000, 0x1e00000)) */
static int fp_valid(uint32_t data, unsigned long num, unsigned long max) {
    uint32_t first;
    if (!(data < (uint64_t)g_x86_arena.size)) return 0;
    if (num > max || max > (unsigned long)BS_FP_MAX_MAX) return 0;
    if (num == 0u) return 1;
    first = fp_rd(data);
    return first >= 0x01a00000u && first < 0x01e00000u;
}

static void sample_flowprobe(X86Cpu* cpu, uint32_t target_vma) {
    uint32_t ret;
    unsigned long n;

    /* Liveness: the first three calls after arming, whatever their target. */
    ret = fp_rd(cpu->esp);
    n = ++s_fp.live_n;
    if (n <= (unsigned long)BS_FP_LIVE_CAP) {
        fp_ensure_alarm();
        fprintf(stderr, "[fp#] live target=0x%08x ret=0x%08x n=%lu\n",
                target_vma, ret, n);
        fflush(stderr);
    }

    /* One compare chain over the four sites. */
    if (target_vma == k_fp_handler_target) {
        n = ++s_fp.handler_n;
        if (n <= (unsigned long)BS_FP_SITE_CAP) {
            fprintf(stderr, "[fp#] handler n=%lu ret=0x%08x\n", n, ret);
            fflush(stderr);
        }
        return;
    }
    if (target_vma == k_fp_playflow) {
        n = ++s_fp.playflow_n;
        if (n <= (unsigned long)BS_FP_SITE_CAP) {
            fprintf(stderr, "[fp#] playflow n=%lu ret=0x%08x\n", n, ret);
            fflush(stderr);
        }
        return;
    }
    if (target_vma == k_fp_pusher) {
        n = ++s_fp.pusher_n;
        if (n <= (unsigned long)BS_FP_SITE_CAP) {
            fprintf(stderr, "[fp#] pusher n=%lu ret=0x%08x\n", n, ret);
            fflush(stderr);
        }
        return;
    }
    if (target_vma == k_fp_add_target && ret == k_fp_add_ret) {
        uint32_t arr = fp_rd(cpu->esp + 4u);
        uint32_t data = fp_rd(arr);
        unsigned long num = (unsigned long)fp_rd(arr + 4u);
        unsigned long max = (unsigned long)fp_rd(arr + 8u);
        int valid = fp_valid(data, num, max);
        n = ++s_fp.add_n;
        s_fp.last_arr = arr; s_fp.last_data = data;
        s_fp.last_num = num; s_fp.last_max = max;
        s_fp.last_valid = valid; s_fp.have_last = 1;
        if (n <= (unsigned long)BS_FP_ADD_CAP) {
            fprintf(stderr, "[fp#] add n=%lu arr=0x%08x data=0x%08x num=%lu max=%lu valid=%d\n",
                    n, arr, data, num, max, valid);
            fflush(stderr);
        }
        return;
    }
}

/* ---- P10-A BS_ZEROPROBE=1: is the object block zeroed before the init writes it? ----
 * C5 (stock UE3) says StaticAllocateObject zeroes the whole PropertiesSize block before the
 * class constructor, so empty TArrays come out {0,0,0}. C10 says this build's path does
 * not. A module-scope read of the path supports C10 but cannot show what a FRESH object
 * actually contains -- this group measures that on real objects.
 *
 * The construct path, disassembled from 0x007fb4e4 (UGameEngine::Init):
 *   0x007fb50a  movl $0x98, (%esp)          ; size  = 0x98 == sizeof(UObject) header
 *   0x007fb502  movl $0x8, 0x4(%esp)        ; align = 8
 *   0x007fb511  calll 0x7eb2d4              ; GMalloc->vtable[+8](size, align) -- NO zero promise
 *                                           ;   0x7eb2d4 reads 0x1bdf728 (GMalloc), tests it,
 *                                           ;   then calll *0x8(%ecx): a plain allocator call.
 *   0x007fb516  movl %eax, %esi             ; esi = the new object
 *   0x007fb518  movl %esi, (%esp)           ; the object becomes the init's first argument
 *   0x007fb51b  calll 0x81090c              ; HEADER INIT, this = esi
 *   0x007fb520                              ; <<<< THE RETURN ADDRESS THIS PROBE KEYS ON >>>>
 *   0x007fb5b1  calll *%eax                 ; eax = [class+0x124]; the class constructor
 *   0x007fb5b3                              ; (the ctor's ret; no longer hooked -- see below)
 *
 * MEASUREMENT POINT: the init call at 0x007fb51b, PRE-INIT. At that instant the block is
 * exactly what GMalloc->Malloc returned: nothing has written it. Window = the whole object
 * block [obj+0x00, obj+0x98) = 24 dwords at obj+0x00 .. obj+0x94, with no exclusion.
 *
 * WHY NOT THE CLASS-CTOR HOOK (the earlier design; this was a real defect, C1). Hooking the
 * ctor's return (0x007fb5b3) measures the block AFTER 0x81090c has written it, and 0x81090c
 * is not a shallow header init -- it drives a constructor chain into the sub-object at
 * obj+0x20: a TSparseArray ctor (0x00c440c0) that writes +0x00/+0x04/+0x08 of the sub-object,
 * calls a TBitArray ctor (0x00beb9d0) at sub-object+0x0c which writes +0x10/+0x14/+0x18,
 * then TSparseArray writes +0x28/+0x2c. Mapped onto the object, that is obj+0x20..+0x28,
 * obj+0x2c..+0x34 and obj+0x48/+0x4c. The previously chosen decisive window
 * [obj+0x2c, obj+0x54) therefore had FIVE of its six dwords written by the init chain
 * (+0x48/+0x4c by TBitArray via sub-object+0x28/+0x2c, plus the sub-object's own words):
 * a post-init window cannot separate allocator dirt from init writes at any bounds. The
 * only clean point is before the call.
 *
 * READING RULES:
 *   nz == 0 at the init entry -> GMalloc returned ZEROED memory for that object.
 *   nz >  0                   -> the allocator returned DIRTY bytes; nz counts the dwords
 *                                that survived, and w00/w04/w08 name the first three.
 * Either way the reading is about THIS allocator path (GMalloc->vtable[+8], size 0x98,
 * align 8) on these objects -- it is not a statement about every allocation in the process.
 *
 * Read-only: 24 bounded dword reads per construction. No guest field is written and no guest
 * function is called.
 */
struct bs_zp_state {
    unsigned long ctors;      /* constructions seen */
    unsigned long nz_gt0;     /* constructions with nz > 0 */
    unsigned long max_nz;     /* largest nz seen */
};
static struct bs_zp_state s_zp;
static volatile int s_zp_alarm_installed = 0;
static struct sigaction s_zp_prev_alarm;

#define BS_ZP_INIT_RET   0x007fb520u  /* return of calll 0x81090c at 0x007fb51b */
#define BS_ZP_BLOCK_HI   0x98u        /* whole object block */
enum { BS_ZP_PRINT_CAP = 8 };

static uint32_t zp_rd(uint32_t p) {
    return (p >= 0x1000u && (uint64_t)p + 4u <= (uint64_t)g_x86_arena.size) ? MEM32(p) : 0u;
}
static void bs_zp_summary(void) {
    char buf[128]; char* p = buf;
    p = bs_dlistpop_str(p, "[zp#] TOTAL ctors=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_zp.ctors);
    p = bs_dlistpop_str(p, " nz_gt0=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_zp.nz_gt0);
    p = bs_dlistpop_str(p, " max_nz=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_zp.max_nz);
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
}
/* Per-group install guard, for the same reason as bs_cc_alarm / bs_fp_alarm: a shared guard
 * would let the second group to arm skip installation and never print its own summary. */
static void bs_zp_alarm(int sig, siginfo_t* info, void* ctx) {
    bs_zp_summary();
    if (s_zp_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_zp_prev_alarm.sa_sigaction) {
            s_zp_prev_alarm.sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (s_zp_prev_alarm.sa_handler == SIG_IGN) {
        return;
    }
    _exit(128 + sig);
}
static void zp_ensure_alarm(void) {
    struct sigaction sa;
    if (__atomic_exchange_n(&s_zp_alarm_installed, 1, __ATOMIC_ACQ_REL)) return;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_zp_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_zp_prev_alarm);
}

static void sample_zeroprobe(X86Cpu* cpu, uint32_t target_vma) {
    uint32_t ret, obj, off;
    unsigned long n, nz = 0ul;

    (void)target_vma;   /* keyed on the return address, not the callee */
    ret = zp_rd(cpu->esp);
    if (ret != BS_ZP_INIT_RET) return;

    /* PRE-INIT: the object is the init's first stack argument and nothing has written it. */
    obj = zp_rd(cpu->esp + 4u);
    /* The whole block must sit inside the arena before any read. */
    if (obj < 0x1000u ||
        (uint64_t)obj + (uint64_t)BS_ZP_BLOCK_HI > (uint64_t)g_x86_arena.size) return;

    zp_ensure_alarm();
    /* The whole object block: nothing has written it yet, so no exclusion is needed. */
    for (off = 0u; off < BS_ZP_BLOCK_HI; off += 4u) {
        if (MEM32(obj + off) != 0u) ++nz;
    }
    n = ++s_zp.ctors;
    if (nz > 0ul) ++s_zp.nz_gt0;
    if (nz > s_zp.max_nz) s_zp.max_nz = nz;
    if (n <= (unsigned long)BS_ZP_PRINT_CAP) {
        fprintf(stderr, "[zp#] preinit n=%lu obj=0x%08x nz=%lu "
                        "w00=0x%08x w04=0x%08x w08=0x%08x\n",
                n, obj, nz,
                MEM32(obj), MEM32(obj + 0x04u), MEM32(obj + 0x08u));
        fflush(stderr);
    }
}

/* ---- P11 BS_FLOWOBJ=1: the screen-flow object census (C11) --------------------------
 * One pair of runs (with and without X86_ARENA_NO_ZERO) answers C11: when a screen-flow
 * object is constructed, what does the block it is built on actually contain?
 *
 * Two constructors are watched, both named in the shipped symbol table, both real bodies
 * (verified by disassembly -- neither is a stub):
 *   0x01194d2a UXScreenFlow_PlayMovie::InternalConstructor(void*)
 *   0x01190322 UXScreenFlow::InternalConstructor(void*)      <- the BASE flow ctor
 * The base ctor is identified by symbol, not guessed: it is the InternalConstructor of the
 * class the derived one is named after. It is accepted here because the brief allows the base
 * "if you can identify it from the same table" -- this is that table.
 *
 * Both are entered through x86_call, so target_vma IS the key (unlike the ClipCtor ctors,
 * which are called from inside lifted bodies); this hook has a reachable input.
 * this = MEM32(cpu->esp + 4) at entry.
 *
 * P11 (this group's first form) measured the block AT the ctor entry, where zeros were
 * informative because the arena was dirty. P11 then zeroed the arena on both carve paths
 * (commit 8dba943), so ctor-entry zeros no longer carry information. P12 therefore keeps the
 * ctor lines as the construction census and adds a LOADED-STATE dump at SIGALRM: by then
 * deserialisation has run and the objects hold their real pointers.
 *
 * The dump is generic (see bs_fo_dump_one): it prints vptr/w28, p44 (the pointer stored at
 * +0x44) and v44 (the screen's vptr, i.e. one dereference through that pointer), the +0x40
 * header with BS_FLOWPROBE's validation, and n28 one hop through
 * w28. It does NOT decide which captured object is a flow and which is a node -- that is
 * the doc's job. The manager's active array is NOT reached here: getting to it needs the
 * GEngine chain, which is Task 2's question and is not guessed here.
 *
 * Read-only: a few bounded dword reads per construction and again at dump time. No guest
 * field is written and no guest function is called.
 */
#define BS_FO_KEEP      8     /* addresses kept per ctor kind for the loaded-state dump */

struct bs_fo_state {
    unsigned long ctor_n;     /* PlayMovie ctor hits */
    unsigned long base_n;     /* base flow ctor hits */
    /* P12: addresses kept for the loaded-state dump at SIGALRM (the object is fully
     * deserialised by then; a tick hook would sample it mid-load). */
    uint32_t play[BS_FO_KEEP];  /* PlayMovie ctor objects */
    uint32_t base[BS_FO_KEEP];  /* base flow ctor objects */
    unsigned int play_kept, base_kept;
};
static struct bs_fo_state s_fo;
static volatile int s_fo_alarm_installed = 0;
static struct sigaction s_fo_prev_alarm;

#define BS_FO_PLAYMOVIE 0x01194d2au
#define BS_FO_BASE      0x01190322u
enum { BS_FO_PRINT_CAP = 4 };

static uint32_t fo_rd(uint32_t p) {
    return (p >= 0x1000u && (uint64_t)p + 4u <= (uint64_t)g_x86_arena.size) ? MEM32(p) : 0u;
}
/* P12 loaded-state dump for one kept object. Generic by design: the captured addresses come
 * from two different ctors (base 0x01190322 = a UXScreenFlow, PlayMovie 0x01194d2a = a node),
 * so this prints what is there and does NOT decide which object is a flow and which is a node.
 * The doc interprets; the probe only reports. Every read is arena-checked at dump time, because
 * an object kept at construction may since have been freed or recycled.
 *
 *   v44 = MEM32(MEM32(this+0x44))  -- the SCREEN'S VPTR: the pointer stored at +0x44 is
 *                   dereferenced once and that word is printed. The stored pointer itself is
 *                   printed separately as p44, so the two are never conflated. If the inner
 *                   pointer fails the arena check, v44 prints 0x00000000 and the line carries
 *                   a v44bad=1 suffix -- otherwise an unreadable pointer would be
 *                   indistinguishable from a genuine null.
 *   v40/a40n/a40m = the +0x40 TArray header, validated with fp_valid (BS_FLOWPROBE's rule:
 *                   data in arena, num <= max <= 4096, and a non-empty array's first element
 *                   in [0x01a00000, 0x01e00000)). Those vtable bounds are BS_FLOWPROBE's,
 *                   which targeted an array of UObjects; if a flow's +0x40 holds a different
 *                   element type then valid=0 means "not an array of that shape", not
 *                   necessarily "not an array" -- read a40n/a40m alongside it.
 *                   NOTE: +0x40 holds SMALL INTEGERS in these objects (observed v40=0x1).
 *                   For such an object the probe reports a40n=a40m=0, valid=0 because the
 *                   value is not an array header at all, not because the array is broken.
 *   n28 = MEM32(w28)              -- first word at the +0x28 pointer (the generic follow-up);
 *                   arena-checked before the hop. */
static void bs_fo_dump_one(uint32_t obj, unsigned long idx, const char* kind) {
    uint32_t vptr, w28, p44, v40, v44 = 0u, n28 = 0u;
    unsigned long a40n = 0ul, a40m = 0ul;
    int valid40 = 0, v44bad = 0;

    /* 0x48 covers every field read below (highest is +0x44). */
    if (obj < 0x1000u || (uint64_t)obj + 0x48u > (uint64_t)g_x86_arena.size) return;
    vptr = MEM32(obj);
    w28  = MEM32(obj + 0x28u);
    p44  = fo_rd(obj + 0x44u);      /* the STORED pointer at +0x44 */
    v40  = fo_rd(obj + 0x40u);
    /* v44 is the screen's VPTR: one dereference of the pointer held at +0x44. The inner
     * pointer is arena-checked first; on failure v44 stays 0 and the line is marked v44bad=1
     * so a null and an unreadable pointer are distinguishable from a genuine 0x00000000. */
    if (p44 >= 0x1000u && (uint64_t)p44 + 4u <= (uint64_t)g_x86_arena.size)
        v44 = MEM32(p44);
    else
        v44bad = 1;
    if (w28 >= 0x1000u && (uint64_t)w28 + 4u <= (uint64_t)g_x86_arena.size)
        n28 = MEM32(w28);
    if (v40 >= 0x1000u && (uint64_t)v40 + 12u <= (uint64_t)g_x86_arena.size) {
        const uint32_t data = MEM32(v40), num = MEM32(v40 + 4u), max = MEM32(v40 + 8u);
        a40n = (unsigned long)num;
        a40m = (unsigned long)max;
        valid40 = fp_valid(data, a40n, a40m);
    }
    fprintf(stderr, "[fo#] state n=%lu this=0x%08x vptr=0x%08x w28=0x%08x v44=0x%08x "
                    "v40=0x%08x a40n=%lu a40m=%lu valid=%d n28=0x%08x kind=%s p44=0x%08x%s\n",
            idx, obj, vptr, w28, v44, v40, a40n, a40m, valid40, n28, kind, p44,
            v44bad ? " v44bad=1" : "");
    fflush(stderr);
}

static void bs_fo_summary(void) {
    char buf[160]; char* p = buf;
    p = bs_dlistpop_str(p, "[fo#] TOTAL ctors=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_fo.ctor_n);
    p = bs_dlistpop_str(p, " base=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_fo.base_n);
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
}

/* Called from bs_fo_alarm before chaining: the dump happens here, not on a tick hook. */
static void bs_fo_dump_state(void) {
    unsigned int i;
    for (i = 0; i < s_fo.play_kept; ++i)
        bs_fo_dump_one(s_fo.play[i], (unsigned long)(i + 1u), "playmovie");
    for (i = 0; i < s_fo.base_kept; ++i)
        bs_fo_dump_one(s_fo.base[i], (unsigned long)(i + 1u), "base");
}
/* Per-group install guard, same reason as the sibling groups: a shared guard would let the
 * second group to arm skip installation and never print its own summary. */
static void bs_fo_alarm(int sig, siginfo_t* info, void* ctx) {
    bs_fo_summary();
    bs_fo_dump_state();
    if (s_fo_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_fo_prev_alarm.sa_sigaction) {
            s_fo_prev_alarm.sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (s_fo_prev_alarm.sa_handler == SIG_IGN) {
        return;
    }
    _exit(128 + sig);
}
static void fo_ensure_alarm(void) {
    struct sigaction sa;
    if (__atomic_exchange_n(&s_fo_alarm_installed, 1, __ATOMIC_ACQ_REL)) return;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_fo_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_fo_prev_alarm);
}

static void sample_flowobj(X86Cpu* cpu, uint32_t target_vma) {
    uint32_t obj, vptr;
    unsigned long n;
    int is_base;

    if (target_vma == BS_FO_PLAYMOVIE) is_base = 0;
    else if (target_vma == BS_FO_BASE) is_base = 1;
    else return;

    fo_ensure_alarm();
    obj = fo_rd(cpu->esp + 4u);
    /* Bounds-check the object before any field read (0x48-4 covers w44 below). */
    if (obj < 0x1000u ||
        (uint64_t)obj + 0x48u > (uint64_t)g_x86_arena.size) return;

    vptr = MEM32(obj);
    /* Keep the address for the SIGALRM loaded-state dump (first 8 per ctor kind). */
    if (is_base) {
        if (s_fo.base_kept < (unsigned int)BS_FO_KEEP) s_fo.base[s_fo.base_kept++] = obj;
    } else {
        if (s_fo.play_kept < (unsigned int)BS_FO_KEEP) s_fo.play[s_fo.play_kept++] = obj;
    }
    n = is_base ? ++s_fo.base_n : ++s_fo.ctor_n;
    if (n <= (unsigned long)BS_FO_PRINT_CAP) {
        fprintf(stderr, "[fo#] ctor n=%lu this=0x%08x vptr=0x%08x w28=0x%08x w44=0x%08x%s\n",
                n, obj, vptr, MEM32(obj + 0x28u), MEM32(obj + 0x44u),
                is_base ? " base=1" : "");
        fflush(stderr);
    }
}

/* ---- P12 Task 2 BS_SUPPLYFLOW=1: one gated PlayFlow call -----------------------------
 * Task 1's measurement (2/2 runs, 18 objects): base-ctor objects carry vptr 0x01ac8a28, several
 * have w28 = a playmovie object whose first word is 0x01b86098 (the flow's root node), and the
 * playmovie nodes carry w44 = a non-null screen (6 of 7). That is the selection rule used here.
 *
 * SELECTION (first match wins, both validated):
 *   1. an explicit flow vptr: base object with [this] == 0x01b86138 (P5 C1: InWorldMenuFlow);
 *   2. else the base object whose [this+0x28] passes the arena check and whose [w28] == 0x01b86098
 *      (the PlayMovie vtable) -- the object with w28 == 0 is skipped (likely a CDO).
 * The explicit test is preferred, exactly as the brief asks.
 *
 * PC CHAIN, replicating 0x0113dea8 instruction for instruction (no invention):
 *   GEngine = [0x1a3d5a4]
 *   pc = [GEngine + 0x1920]
 *   localplayer = [GEngine + 0x1bc]
 *   if (localplayer && call 0x138022e(localplayer) != 0)     ; 0x138022e = ([lp+0x12c] >> 4) & 1
 *       owner = [call 0x13801ee(localplayer) + 0x0]          ; 0x13801ee = [lp+0x338]
 *       pc = [[GEngine + 0x1b0] + 0x2c] -> +0x1920           ; [..][+0x2c][+0x1920]
 * Both 0x138022e and 0x13801ee are a 6-byte and a 5-byte accessor respectively; this probe reads
 * their fields DIRECTLY rather than calling them, because a probe must never call a guest
 * function to prepare a measurement (that would perturb the very state it is reading). Every
 * hop is printed so the chain can be audited against the disassembly.
 *
 * INJECTION PATH: the round-10 precedent (sample_notify_injection above), not a new mechanism.
 * A frame is written 16 bytes below cpu->esp -> at the x86_call entry boundary cpu->esp points
 * at the return-address slot, so the callee sees [esp+4]=arg0, [esp+8]=arg1. x86_call is invoked
 * with cpu->esp = frame, then the saved cpu is restored so the injection is transparent.
 *
 * TRIGGER: first [gl-frame] tick >= 1200. That field is g_bs_swap_count, NOT g_bs_tick_count --
 * checked against thunk_bridge.c:5157, which prints its local swap counter `sc`. The supply
 * therefore keys on the swap counter, which is what the [gl-frame] line and the acceptance
 * tick basis actually report. The object is fully deserialised well before tick 1200.
 * ONE SHOT: s_fired is set with __atomic_exchange BEFORE the call, so a re-entrant or repeated
 * pass cannot supply twice.
 * ABORT: any validation failure prints [sf#] ABORT reason=... and issues NO call.
 */
#define BS_SF_PLAYFLOW   0x0118f98au
#define BS_SF_FLOW_VPTR  0x01b86138u   /* InWorldMenuFlow (P5 C1) -- explicit test, preferred */
#define BS_SF_NODE_VPTR  0x01b86098u   /* PlayMovie vtable, the node's first word */
#define BS_SF_GENGINE    0x1a3d5a4u    /* the global 0x0113dea8 reads */
#define BS_SF_TRIGGER    1200ull

/* Deferred extern: the shared declaration sits at :9893, below this group. Declared here per
 * the one-off-diagnostic convention so the group is self-contained. */
extern volatile unsigned g_bs_swap_count;

/* One abort line, with the facts that make it actionable: which hop failed, and the two
 * observations that explain why the pc chain cannot be walked at the trigger point.
 * gameplayers = [GEngine+0x1b0]; eng_1920 = [GEngine+0x1920] read AS IF GEngine were the
 * player controller (see the chain note in sample_supplyflow). */
static void bs_sf_abort(const char* reason, uint32_t eng_1920, uint32_t gameplayers) {
    fprintf(stderr, "[sf#] ABORT reason=%s swap=%u tick=%llu eng+1920=0x%08x gameplayers=0x%08x%s\n",
            reason, (unsigned)g_bs_swap_count, (unsigned long long)g_bs_tick_count,
            eng_1920, gameplayers,
            gameplayers == 0u ? " (gameplayers=null: no player controller exists yet)" : "");
    fflush(stderr);
}
static int sf_ok(uint32_t p, uint64_t need) {
    return p >= 0x1000u && (uint64_t)p + need <= (uint64_t)g_x86_arena.size;
}

static void sample_supplyflow(X86Cpu* cpu, uint32_t target_vma) {
    static volatile int s_fired = 0;
    static __thread int s_in_injected_call = 0;

    (void)target_vma;
    if (s_in_injected_call) return;
    if ((unsigned long long)g_bs_swap_count < BS_SF_TRIGGER) return;

    /* ONE ATTEMPT PER BOOT, whatever the outcome. The latch is taken HERE, before any
     * selection or validation work, so an abort cannot leave the trigger open and re-enter
     * on the next x86_call. Earlier this flag was only set on the success path, so a failing
     * chain printed an ABORT line on every single x86_call after swap 1200 -- 65,954 of them
     * in build/p12_sup3.log, which filled the 16 MB log cap and killed the runner with
     * SIGPIPE (EXIT=141) on a boot that was otherwise healthy (MovieInit 2 still printed).
     * Taking the latch up front is what makes 'one line, one attempt' true by construction:
     * there is no path below that can return without having consumed the one attempt. */
    if (__atomic_exchange_n(&s_fired, 1, __ATOMIC_ACQ_REL)) return;

    /* ---- 1. pick the flow object from the base-ctor captures ---- */
    uint32_t flow = 0u, node = 0u, screen = 0u;
    unsigned int i;
    for (i = 0; i < s_fo.base_kept; ++i) {
        const uint32_t o = s_fo.base[i];
        if (!sf_ok(o, 0x48u)) continue;
        if (MEM32(o) == BS_SF_FLOW_VPTR) { flow = o; break; }
    }
    if (flow == 0u) {
        for (i = 0; i < s_fo.base_kept; ++i) {
            const uint32_t o = s_fo.base[i];
            if (!sf_ok(o, 0x48u)) continue;
            const uint32_t w28 = MEM32(o + 0x28u);
            if (!sf_ok(w28, 4u)) continue;              /* skips w28 == 0 (likely a CDO) */
            if (MEM32(w28) == BS_SF_NODE_VPTR) { flow = o; node = w28; break; }
        }
    } else if (sf_ok(flow + 0x28u, 4u)) {
        const uint32_t w28 = MEM32(flow + 0x28u);
        if (sf_ok(w28, 4u) && MEM32(w28) == BS_SF_NODE_VPTR) node = w28;
    }
    /* Facts for the abort line, computed once here so every path can report them. */
    /* bs_gengine(): the slot's pointer dereferenced once more -- see the helper's comment. */
    const uint32_t gengine = bs_gengine();
    const uint32_t eng_1920 = sf_ok(gengine, 0x1924u) ? MEM32(gengine + 0x1920u) : 0u;
    const uint32_t gameplayers = sf_ok(gengine, 0x1b4u) ? MEM32(gengine + 0x1b0u) : 0u;

    if (flow == 0u) { bs_sf_abort("no-flow-object", eng_1920, gameplayers); return; }
    if (node != 0u && sf_ok(node + 0x48u, 4u)) screen = MEM32(node + 0x44u);

    /* ---- 2. the pc chain ----
     * WHAT 0x0113dea8 ACTUALLY IS. Its only argument x is a PLAYER CONTROLLER, and the
     * accessor reads the controller's own fields: [x+0x1920] at 0x113deb4. Everything the
     * earlier version of this probe did with GEngine was therefore applying the accessor to
     * the wrong object -- [GEngine+0x1920] is not a controller and read 0x7f7f7f7f (heap
     * padding), which is why every attempt aborted.
     *
     * The chain it really encodes:
     *   pc = [controller + 0x1920]
     *   GamePlayers = [GEngine + 0x1b0]        (0x113dee2) -- the real source of a controller
     *   if (GamePlayers && GamePlayers[0] + 0x2c is valid)
     *       controller = [[GamePlayers[0] + 0x2c]]   -- an element of GamePlayers
     *       pc = [controller + 0x1920]
     * THE BLOCKER: [GEngine+0x1b0] (GamePlayers) is NULL at swap 1200 -- the same object
     * +0x1b0 was already read as 0 -- so no player controller exists yet at the trigger
     * point and the chain cannot be walked. That is a fact about the boot, not a probe bug:
     * the supply needs a later trigger (when a controller has been spawned) or a different
     * pc source. No second chain is invented here; the abort reports the blocker. */
    const uint32_t hop_1bc = gameplayers;   /* GamePlayers, [GEngine+0x1b0] */
    if (gengine == 0u) { bs_sf_abort("gengine-null", eng_1920, gameplayers); return; }
    if (hop_1bc == 0u) {
        /* No GamePlayers array at all: there is no player controller to pass as pc. */
        bs_sf_abort("gameplayers-null", eng_1920, gameplayers);
        return;
    }
    const uint32_t hop_12c     = sf_ok(hop_1bc, 0x130u)  ? MEM32(hop_1bc + 0x12cu)  : 0u;
    const int      pred        = (int)((hop_12c >> 4) & 1u);          /* 0x138022e */
    const uint32_t hop_338     = sf_ok(hop_1bc, 0x33cu)  ? MEM32(hop_1bc + 0x338u)  : 0u; /* 0x13801ee */
    const uint32_t hop_1b0_0   = sf_ok(hop_1bc, 4u)      ? MEM32(hop_1bc)           : 0u;
    const uint32_t hop_2c      = sf_ok(hop_1b0_0, 0x30u) ? MEM32(hop_1b0_0 + 0x2cu) : 0u;
    const uint32_t hop_2c_1920 = sf_ok(hop_2c, 0x1924u)  ? MEM32(hop_2c + 0x1920u)  : 0u;

    fprintf(stderr,
            "[sf#] chain gengine=0x%08x eng+1920=0x%08x gameplayers=0x%08x lp+12c=0x%08x pred=%d "
            "lp+338=0x%08x +1b0[0]=0x%08x +2c=0x%08x +2c+1920=0x%08x\n",
            gengine, eng_1920, gameplayers, hop_12c, pred, hop_338,
            hop_1b0_0, hop_2c, hop_2c_1920);
    fflush(stderr);

    /* GamePlayers[0]+0x2c yields the controller; pc is that controller's +0x1920. */
    uint32_t pc = 0u;
    if (hop_1bc != 0u && pred != 0) pc = hop_2c_1920;
    if (!sf_ok(pc, 0x08u)) {
        bs_sf_abort(hop_1bc != 0u && pred != 0 ? "pc-fallback-oob" : "pc-no-controller",
                    eng_1920, gameplayers);
        return;
    }

    /* ---- 3. prepare the frame (round-10 mechanism) and fire once ---- */
    const uint32_t frame_esp = cpu->esp - 16u;
    if (frame_esp < 0x1000u || frame_esp > g_x86_arena.stack_top) {
        bs_sf_abort("frame-outside-guest-stack", eng_1920, gameplayers);
        return;
    }

    /* The one attempt was already consumed at entry (see the latch above); no second check. */
    fprintf(stderr, "[sf#] supply flow=0x%08x pc=0x%08x node=0x%08x screen=0x%08x swap=%u tick=%llu\n",
            flow, pc, node, screen, (unsigned)g_bs_swap_count, (unsigned long long)g_bs_tick_count);
    fflush(stderr);

    MEM32(frame_esp)      = 0xdead0002u;   /* sentinel return, distinct from the notify probe */
    MEM32(frame_esp + 4u) = flow;          /* PlayFlow(flow, playerController) */
    MEM32(frame_esp + 8u) = pc;
    MEM32(frame_esp + 12u) = 0u;

    const X86Cpu saved = *cpu;
    cpu->esp = frame_esp;
    cpu->eip = 0u;
    s_in_injected_call = 1;
    x86_call(cpu, BS_SF_PLAYFLOW);
    s_in_injected_call = 0;

    fprintf(stderr, "[sf#] ret eax=0x%08x tick=%llu esp=0x%08x\n",
            (unsigned int)cpu->eax, (unsigned long long)g_bs_tick_count, cpu->esp);
    fflush(stderr);
    *cpu = saved;   /* transparent: restore ESP/regs/flags after the injected call */
}
/* ---- P14 BS_GAMEPLAYERS=1: sample the transition gate's four dwords ------------------
 * P13 named the gate. Disassembly tail, re-verified from the binary at 0x00b42984:
 *   b42984: 8b 05 a4 d5 a3 01     movl 0x1a3d5a4, %eax    ; eax = &GEngine slot
 *   b42989: 8b 08                 movl (%eax), %ecx        ; ecx = GEngine  (a POINTER)
 *   b4298b: 83 be b4 01 00 00 00  cmpl $0x0, 0x1b4(%ecx)   ; GamePlayers.Num
 *   b42992: 0f 8e ...             jle  <skip>              ; gate: Num <= 0 -> skip
 * The gate's own loop then indexes +0x1b0 as an array base:
 *   b42996: 8b 81 b0 01 00 00     movl 0x1b0(%ecx), %eax
 *   b4299c: 8b 04 87              movl (%eax,%edi,4), %eax
 * which confirms the TArray layout: data = +0x1b0, num = +0x1b4, max = +0x1b8.
 * A full __text census found no store to this count, so whether it ever leaves zero in a
 * real boot is the open fact -- and it is what the next plan turns on.
 *
 * THE READER, as the code now does it:
 *   engine = bs_gengine()            == MEM32(MEM32(0x01a3d5a4))
 *   data   = MEM32(engine + 0x1b0)
 *   num    = (long)MEM32(engine + 0x1b4)     signed: the gate compares with jle
 *   max    = MEM32(engine + 0x1b8)
 * IMPORTANT: 0x01a3d5a4 holds a POINTER to the slot's occupant; GEngine itself is the NEXT
 * dereference. The gate spends two loads to reach it (b42984 movl 0x1a3d5a4,%eax then b42989
 * movl (%eax),%ecx). Reading only the slot yields an address in __DATA, not the engine -- the
 * bug this probe shipped with before P39, which is why every site now goes through
 * bs_gengine() at the top of this file.
 * It is re-read on every sample, never cached: the pointer can be assigned after boot.
 *
 * CADENCE (never per call): the first 5 distinct swaps, then every 300th swap, plus every
 * change of num. The swap counter is g_bs_swap_count -- the same ticker the [gl-frame] line
 * prints. g_bs_tick_count is a DIFFERENT counter and is deliberately not used as the ticker.
 *
 * SAMPLING LIMIT, stated because it bounds what a zero TOTAL means. This samples AT MOST ONE
 * observation per swap. A num that rises and falls back to zero inside a single swap is
 * therefore invisible, and num_nonzero counts SAMPLES with num > 0, not transitions. So
 * 'num_nonzero=0' reads as 'no sampled swap had a non-zero count', which is the strongest
 * claim a per-swap probe can make; proving the count is never written would need a store
 * watchpoint, not this probe. The counter is honest about that in its name.
 *
 * Read-only: two bounded dword reads for the engine plus three field reads, plus at most three
 * more for the first element (elem, elem2, elemp) when the array is non-empty and in range.
 * No guest field is written, no guest function is called.
 */
#define BS_GP_ENGINE_SLOT 0x01a3d5a4u
#define BS_GP_GATE_VMA    0x00b42984u
#define BS_GP_OFF_DATA    0x1b0u
#define BS_GP_OFF_NUM     0x1b4u
#define BS_GP_OFF_MAX     0x1b8u

struct bs_gp_state {
    unsigned long samples;       /* samples taken */
    unsigned long num_nonzero;   /* samples where num > 0 */
    long last_num;               /* last observed num, for change detection */
    unsigned long last_swap;     /* last swap sampled, 0 = none yet */
    int seeded;                  /* last_swap is valid */
    unsigned long first_nonzero_swap;  /* 0 = none seen */
    int have_nonzero;
};
static struct bs_gp_state s_gp;
static volatile int s_gp_alarm_installed = 0;
static struct sigaction s_gp_prev_alarm;
/* gp_rd removed: its only caller read the GEngine SLOT, which was the bug fixed here. The
 * slot read now lives inside bs_gengine(); field reads are bounds-checked inline below. */
static void bs_gp_summary(void) {
    char buf[192]; char* p = buf;
    p = bs_dlistpop_str(p, "[gp#] TOTAL samples=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_gp.samples);
    p = bs_dlistpop_str(p, " num_nonzero=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_gp.num_nonzero);
    p = bs_dlistpop_str(p, " first_nonzero_swap=");
    if (s_gp.have_nonzero) p = bs_dlistpop_u64(p, (unsigned long long)s_gp.first_nonzero_swap);
    else p = bs_dlistpop_str(p, "<none>");
    /* gatebody: samples in which GamePlayers.num > 0. The gate body at 0xb42984 is NOT a call
     * target -- it is mid-function inside x86_sub_00b42914 -- so bs_diag_on_call can never see
     * it, and this is the closest read-only stand-in: num > 0 is exactly the condition that
     * lets the gate fall through past its jle into the loop. It counts SAMPLES, not iterations. */
    p = bs_dlistpop_str(p, " gatebody=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_gp.num_nonzero);
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
}
/* Per-group install guard, same reason as the sibling groups: a shared guard would let the
 * second group to arm skip installation and never print its own summary. */
static void bs_gp_alarm(int sig, siginfo_t* info, void* ctx) {
    bs_gp_summary();
    if (s_gp_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_gp_prev_alarm.sa_sigaction) {
            s_gp_prev_alarm.sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (s_gp_prev_alarm.sa_handler == SIG_IGN) {
        return;
    }
    _exit(128 + sig);
}
static void gp_ensure_alarm(void) {
    struct sigaction sa;
    if (__atomic_exchange_n(&s_gp_alarm_installed, 1, __ATOMIC_ACQ_REL)) return;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_gp_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_gp_prev_alarm);
}

static void sample_gameplayers(X86Cpu* cpu, uint32_t target_vma) {
    unsigned long swap;
    int due;
    (void)target_vma;
    (void)cpu;

    swap = (unsigned long)g_bs_swap_count;
    /* One compare before anything else: nothing to do until the swap counter moves. */
    if (s_gp.seeded && swap == s_gp.last_swap) return;

    gp_ensure_alarm();
    s_gp.seeded = 1;
    s_gp.last_swap = swap;

    /* The slot holds a POINTER to GEngine, and the OBJECT is one more dereference away.
     * bs_gengine() reads it fresh every sample (the slot can be assigned after boot). */
    {
        uint32_t engine   = bs_gengine();
        uint32_t data     = 0u;
        long     num      = 0;
        long     max      = 0;
        uint32_t elem     = 0u;   /* [data]: the first element -- a POINTER to the object */
        uint32_t elem2    = 0u;   /* [data+4]: the next word, object-looking or not */
        uint32_t elemp    = 0u;   /* [elem]: the object's own vptr (the class address) */
        int      changed;

        /* Only read the fields once GEngine itself is in the arena. */
        if (engine >= 0x1000u &&
            (uint64_t)engine + (uint64_t)BS_GP_OFF_MAX + 4u <= (uint64_t)g_x86_arena.size) {
            data = MEM32(engine + BS_GP_OFF_DATA);
            num  = (long)MEM32(engine + BS_GP_OFF_NUM);
            max  = (long)MEM32(engine + BS_GP_OFF_MAX);
        }

        /* DISAMBIGUATION: num>0 proves the array is NON-EMPTY, not that it holds a
         * ULocalPlayer. Reading the element turns that into a class.
         *
         * [data] and [data+4] are the element's first two words (one 8-byte window). The
         * element is a POINTER to the object, not the vtable itself, so one word of the
         * object is needed: elemp = MEM32(elem) is its own vptr, and that vptr's [-4] names
         * the class statically -- no vtable follow-through here, the address is printed and
         * resolved offline.
         *
         * Three words total. elem is bounds-checked as its own 4-byte window before elemp is
         * read, so a stale element pointer yields elemp=0 rather than a fault. Each column is
         * 0 when the read it represents did not happen, so a zero means 'not read', not
         * 'read a zero'. */
        if (data && num > 0 && data >= 0x1000u &&
            (uint64_t)data + 8u <= (uint64_t)g_x86_arena.size) {
            elem  = MEM32(data);
            elem2 = MEM32(data + 4u);
            /* Second check, on the element itself: it may be null or out of range even
             * though the array slot is valid. */
            if (elem >= 0x1000u && (uint64_t)elem + 4u <= (uint64_t)g_x86_arena.size) {
                elemp = MEM32(elem);
            }
        }

        changed = (s_gp.samples == 0ul) || (num != s_gp.last_num);
        due = (s_gp.samples < 5ul) ||
              (swap % 300ul == 0ul) ||
              changed;
        s_gp.last_num = num;
        if (!due) return;

        s_gp.samples++;
        if (num > 0) {
            s_gp.num_nonzero++;
            if (!s_gp.have_nonzero) {
                s_gp.have_nonzero = 1;
                s_gp.first_nonzero_swap = swap;
            }
        }
        fprintf(stderr, "[gp#] tick n=%lu swap=%lu eng=0x%08x data=0x%08x num=%ld max=%ld "
                        "elem=0x%08x elem2=0x%08x elemp=0x%08x\n",
                s_gp.samples, swap, engine, data, num, max, elem, elem2, elemp);
        fflush(stderr);
    }
}
/* ---- P20 BS_MGRSCAN=1: the gate sample plus a scan for a live UXScreenManager ---------
 * Two questions in one run, because both are about the same boot state: does the transition
 * gate's count ever leave zero (P14 saw it stay 0), and does the engine ever hold its own
 * UXScreenManager object at all? Nobody has looked for one.
 *
 * Gate (same fields as the P14 group, verified there from 0x00b42984):
 *   engine = bs_gengine()        -- == MEM32(MEM32(0x01a3d5a4)); the slot holds a POINTER to the
 *                                   engine, so two dereferences are needed (see the helper).
 *                                   Re-read every sample, never cached.
 *   data   = MEM32(engine+0x1b0)   num = (signed)MEM32(engine+0x1b4)   max = MEM32(engine+0x1b8)
 *
 * Manager vtable 0x01b85f48 is P6 C8's UXScreenManager (UXScreenManager has ctor/dtor symbols
 * in the shipped table but no vtable symbol, so this address is taken from that record, not
 * from the symbol table). The scan looks for that word anywhere in [0x04000000, heap_top), in
 * 4-byte steps, capped at 16M dwords (64 MB) -- the same bounded idiom BS_VPVT already uses.
 * 0x04000000 is bs_arena_init's initial heap_top, i.e. the floor of the guest heap.
 *
 * Checkpoints are swaps 300 / 1200 / 2400, each once. The ticker is g_bs_swap_count, the same
 * counter [gl-frame] tick= prints; g_bs_tick_count is a different counter and is not used here.
 *
 * Read-only: the gate fields plus one bounded pass over the heap per checkpoint. No guest
 * field is written, no guest function is called. Every hit is re-validated in the arena before
 * its fields are read.
 */
#define BS_MG_ENGINE_SLOT 0x01a3d5a4u
#define BS_MG_OFF_DATA    0x1b0u
#define BS_MG_OFF_NUM     0x1b4u
#define BS_MG_OFF_MAX     0x1b8u
#define BS_MG_VTBL        0x01b85f48u
#define BS_MG_HEAP_LO     0x04000000u
#define BS_MG_PRINT_HITS  4u          /* first 4 addresses per checkpoint */
enum { BS_MG_SCAN_DWORDS = 16u * 1024u * 1024u,   /* 64 MB cap */
       BS_MG_CPS = 3 };
static const unsigned long k_mg_cp[BS_MG_CPS] = { 300ul, 1200ul, 2400ul };

struct bs_mg_state {
    unsigned long checkpoints;   /* checkpoints taken */
    unsigned long hits_max;      /* largest hit count seen at any checkpoint */
    long          num_max;       /* largest num seen */
    unsigned long last_swap;
    int seeded;
    int cp_next;                 /* index of the next checkpoint to take */
};
static struct bs_mg_state s_mg;
static volatile int s_mg_alarm_installed = 0;
static struct sigaction s_mg_prev_alarm;
static uint32_t mg_rd(uint32_t p) {
    return (p >= 0x1000u && (uint64_t)p + 4u <= (uint64_t)g_x86_arena.size) ? MEM32(p) : 0u;
}
static void bs_mg_summary(void) {
    char buf[192]; char* p = buf;
    p = bs_dlistpop_str(p, "[mgr#] TOTAL checkpoints=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_mg.checkpoints);
    p = bs_dlistpop_str(p, " hits_max=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_mg.hits_max);
    p = bs_dlistpop_str(p, " num_max=");
    p = bs_dlistpop_u64(p, (unsigned long long)(s_mg.num_max > 0 ? s_mg.num_max : 0));
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
}
/* Per-group install guard, same reason as the sibling groups: a shared guard would let the
 * second group to arm skip installation and never print its own summary. */
static void bs_mg_alarm(int sig, siginfo_t* info, void* ctx) {
    bs_mg_summary();
    if (s_mg_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_mg_prev_alarm.sa_sigaction) {
            s_mg_prev_alarm.sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (s_mg_prev_alarm.sa_handler == SIG_IGN) {
        return;
    }
    _exit(128 + sig);
}
static void mg_ensure_alarm(void) {
    struct sigaction sa;
    if (__atomic_exchange_n(&s_mg_alarm_installed, 1, __ATOMIC_ACQ_REL)) return;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_mg_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_mg_prev_alarm);
}

/* One capped, 4-byte-step pass over [lo, heap_top). Returns the TRUE hit count and fills at most
 * `cap` addresses into out[] -- so 'hits=' is the real number even when more than 4 managers
 * exist, and only the printed addresses are truncated. The cap that matters is on the SCAN, not
 * on the count: at most BS_MG_SCAN_DWORDS dwords (64 MB) per checkpoint, so a pathological heap
 * cannot turn this into an unbounded walk. */
static unsigned long mg_scan(uint32_t heap_top, uint32_t lo, uint32_t* out, unsigned long cap) {
    uint32_t hi = heap_top;
    unsigned long nhits = 0ul, i, n;
    if ((uint64_t)hi > (uint64_t)g_x86_arena.size) hi = (uint32_t)g_x86_arena.size;
    if (lo < BS_MG_HEAP_LO || lo > hi) lo = BS_MG_HEAP_LO;
    n = ((uint64_t)lo + (uint64_t)BS_MG_SCAN_DWORDS * 4u > (uint64_t)hi)
        ? ((uint64_t)hi > (uint64_t)lo ? ((uint64_t)hi - (uint64_t)lo) / 4u : 0u)
        : (unsigned long)BS_MG_SCAN_DWORDS;
    for (i = 0ul; i < n; ++i) {
        const uint32_t addr = lo + (uint32_t)(i * 4ul);
        if (MEM32(addr) == BS_MG_VTBL) {
            if (nhits < cap) out[nhits] = addr;
            nhits++;
        }
    }
    return nhits;
}

static void sample_mgrscan(X86Cpu* cpu, uint32_t target_vma) {
    unsigned long swap;
    uint32_t engine, data, num_raw;
    long num;
    (void)target_vma;
    (void)cpu;

    swap = (unsigned long)g_bs_swap_count;
    /* One compare before anything else: nothing to do until the swap counter moves. */
    if (s_mg.seeded && swap == s_mg.last_swap) return;
    s_mg.seeded = 1;
    s_mg.last_swap = swap;

    /* Sample the gate on EVERY swap change, cheaply (three bounded reads).
     * bs_gengine(), not the slot itself: the slot's value is one pointer short. */
    engine = bs_gengine();
    data = 0u; num_raw = 0u;
    if (engine >= 0x1000u &&
        (uint64_t)engine + (uint64_t)BS_MG_OFF_MAX + 4u <= (uint64_t)g_x86_arena.size) {
        data    = MEM32(engine + BS_MG_OFF_DATA);
        num_raw = MEM32(engine + BS_MG_OFF_NUM);
    }
    num = (long)num_raw;                 /* +0x1b4 is signed; the gate uses jle */
    if (num > s_mg.num_max) s_mg.num_max = num;

    /* Checkpoints: swaps 300 / 1200 / 2400, each once. */
    if (s_mg.cp_next < BS_MG_CPS && swap >= k_mg_cp[s_mg.cp_next]) {
        uint32_t hits[BS_MG_PRINT_HITS];
        unsigned long nhits;
        unsigned int i;
        char buf[256]; char* p = buf;

        mg_ensure_alarm();
        for (i = 0u; i < BS_MG_PRINT_HITS; ++i) hits[i] = 0u;
        nhits = mg_scan(g_x86_arena.heap_top, BS_MG_HEAP_LO, hits, BS_MG_PRINT_HITS);
        s_mg.cp_next++;
        s_mg.checkpoints++;
        if (nhits > s_mg.hits_max) s_mg.hits_max = nhits;

        p = bs_dlistpop_str(p, "[mgr#] swap=");
        p = bs_dlistpop_u64(p, swap);
        p = bs_dlistpop_str(p, " num=");
        p = bs_dlistpop_u64(p, (unsigned long long)(num > 0 ? num : 0));
        p = bs_dlistpop_str(p, " data=");
        p = bs_dlistpop_hex32(p, data);
        p = bs_dlistpop_str(p, " hits=");
        p = bs_dlistpop_u64(p, nhits);
        *p++ = '\n';
        (void)!write(2, buf, (size_t)(p - buf));

        for (i = 0u; i < BS_MG_PRINT_HITS && (unsigned long)i < nhits; ++i) {
            const uint32_t obj = hits[i];
            uint32_t vptr = 0u, v40 = 0u;
            unsigned long n40 = 0ul, m40 = 0ul;
            int valid40 = 0;
            char hb[192]; char* hq = hb;

            /* Re-validate before reading fields: a hit is just a word that matched. */
            if (obj >= 0x1000u && (uint64_t)obj + 0x44u <= (uint64_t)g_x86_arena.size) {
                vptr = MEM32(obj);
                v40  = mg_rd(obj + 0x40u);
                if (v40 >= 0x1000u && (uint64_t)v40 + 12u <= (uint64_t)g_x86_arena.size) {
                    const uint32_t d = MEM32(v40), nn = MEM32(v40 + 4u), mm = MEM32(v40 + 8u);
                    n40 = (unsigned long)nn;
                    m40 = (unsigned long)mm;
                    valid40 = fp_valid(d, n40, m40);
                }
            }
            hq = bs_dlistpop_str(hq, "[mgr#] hit=");
            hq = bs_dlistpop_hex32(hq, obj);
            hq = bs_dlistpop_str(hq, " vptr=");
            hq = bs_dlistpop_hex32(hq, vptr);
            hq = bs_dlistpop_str(hq, " w40=");
            hq = bs_dlistpop_hex32(hq, v40);
            hq = bs_dlistpop_str(hq, " n40=");
            hq = bs_dlistpop_u64(hq, (unsigned long long)n40);
            hq = bs_dlistpop_str(hq, " m40=");
            hq = bs_dlistpop_u64(hq, (unsigned long long)m40);
            hq = bs_dlistpop_str(hq, " valid=");
            hq = bs_dlistpop_u64(hq, (unsigned long long)(unsigned)valid40);
            *hq++ = '\n';
            (void)!write(2, hb, (size_t)(hq - hb));
        }
    }
}
/* ---- P22 BS_HANDDRAW=1: hand-call the character Display ------------------------------
 * P21 showed the UI DRAW CHAIN is compiled to stubs: nothing in the normal tick reaches a
 * real renderer for the loading-screen content. The one live display path in the image is
 * GFxGenericCharacter::Display (0x6ed29c), which is slot 0 of vtable 0x1b063c0 -- verified
 * by reading the file: d32(0x1b063c0) == 0x6ed29c. This group finds live characters carrying
 * that vtable and calls Display on each ONCE, so a run can show whether anything at all
 * reaches the screen when the draw is issued by hand.
 *
 * THE DISPLAY BODY, disassembled (and this is why the probe adds a check the body lacks):
 *   6ed2a2: movl 0x8(%ebp), %edx     ; edx = this
 *   6ed2a5: movl 0x78(%edx), %eax    ; eax = this->+0x78  (the renderer)
 *   6ed2a8: movl (%eax), %ecx        ; ecx = renderer->vptr   <- NO NULL TEST on +0x78
 *   6ed2b8: calll *0x14(%ecx)        ; renderer->vptr[+0x14]
 * A character whose +0x78 is NULL would fault inside the body, so this probe checks +0x78
 * FIRST and skips such a character with a diagnostic instead of handing the guest a crash.
 * That is a probe-side guard, not a change to the guest: the body is called unmodified.
 *
 * WHICH OBJECTS COUNT AS CHARACTERS (corrected: the first version scanned for 0x1b063c0
 * literally and found nothing, because that is GFxGenericCharacter's OWN vtable -- the class
 * that DECLARES Display. Live characters carry DERIVED vtables: the project's records have a
 * sprite container at 0x1b07548 and a GFxEditTextCharacter at 0x1b08238, and neither is the
 * base table. So the test is structural, not equality against one constant:
 *
 *   rule=slot0  a hit object O is a character if d32(O) == V and d32(V) == 0x6ed29c.
 *               This covers the base table AND any derived table that does not override
 *               slot 0. Verified for 0x1b063c0 (slot0 = 0x6ed29c).
 *   rule=known  the two tables the project already has on record, accepted explicitly:
 *               0x1b07548 (sprite container) and 0x1b08238 (GFxEditTextCharacter).
 *               These do NOT match rule=slot0 -- checked in the file: 0x1b07548 slot0 =
 *               0x00748bea, 0x1b08238 slot0 = 0x00768656 (destructors). Their Display sits
 *               at +0x78 instead (0x0074ca8c and GFxEditTextCharacter::Display 0x00768b98),
 *               which the +0x78 mechanism below already handles.
 *
 * The probe prints which rule matched, so a run says whether it found a base-shaped
 * character or one of the two recorded derived ones.
 *
 * THE CALL: x86_call(d32(O), O). For rule=slot0 entries slot 0 IS Display (or a derived
 * Display), so the target is the vtable's own slot 0. For rule=known entries slot 0 is a
 * DESTRUCTOR, not Display -- so those are called through their +0x78 slot instead (see the
 * code), which is where their Display actually lives.
 *
 * THE CONTEXT ARGUMENT IS A PLACEHOLDER. Display's real signature is
 * Display(GFxDisplayContext&); arg2 (ebp+0xc) is passed as 0 here, not as a built context.
 * The body forwards that pointer to renderer->vptr[+0x14], so a renderer that dereferences
 * it will fault. That is a legitimate finding about the limits of calling Display outside
 * the engine's draw pass, not a probe bug -- it is reported, not hidden.
 *
 * Injection path: the P12 precedent (sample_notify_injection) -- a frame written below
 * cpu->esp at the x86_call entry boundary, x86_call, then *cpu = saved to make the injection
 * transparent.
 *
 * Read-only with respect to guest state: the frame is written below the live stack, and the
 * saved cpu is restored afterwards. One pass, at swap 1200 only, at most 8 characters.
 */
#define BS_HD_VTBL      0x1b063c0u   /* GFxGenericCharacter's own table: the slot0 test */
#define BS_HD_DISPLAY   0x6ed29cu    /* slot 0 of that table: the Display we identify */
#define BS_HD_KNOWN_A   0x1b07548u   /* sprite container (project record) */
#define BS_HD_KNOWN_B   0x1b08238u   /* GFxEditTextCharacter (project record) */
#define BS_HD_RENDERER  0x78u
#define BS_HD_HEAP_LO   0x04000000u
#define BS_HD_TRIGGER   1200ul
/* No scan-length constant: the pass runs to heap_top. Only the KEPT addresses are capped. */
enum { BS_HD_MAX_HITS = 8 };

struct bs_hd_state {
    unsigned long hits;      /* objects kept (capped at BS_HD_MAX_HITS) */
    unsigned long matched;   /* objects matched across the WHOLE heap, uncapped */
    unsigned long drawn;     /* Display called */
    unsigned long skipped;   /* skipped (null/out-of-arena renderer) */
    unsigned long faulted;   /* call could not be prepared */
    unsigned long scan_ms;   /* elapsed time of the full pass */
    uint32_t scan_lo, scan_hi;
    int fired;
};
static struct bs_hd_state s_hd;
static volatile int s_hd_alarm_installed = 0;
static struct sigaction s_hd_prev_alarm;
static uint32_t hd_rd(uint32_t p) {
    return (p >= 0x1000u && (uint64_t)p + 4u <= (uint64_t)g_x86_arena.size) ? MEM32(p) : 0u;
}
static void bs_hd_summary(void) {
    char buf[160]; char* p = buf;
    p = bs_dlistpop_str(p, "[hd#] TOTAL hits=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_hd.hits);
    p = bs_dlistpop_str(p, " matched=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_hd.matched);
    p = bs_dlistpop_str(p, " drawn=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_hd.drawn);
    p = bs_dlistpop_str(p, " skipped=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_hd.skipped);
    p = bs_dlistpop_str(p, " faulted=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_hd.faulted);
    p = bs_dlistpop_str(p, " ms=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_hd.scan_ms);
    p = bs_dlistpop_str(p, " lo=");
    p = bs_dlistpop_hex32(p, s_hd.scan_lo);
    p = bs_dlistpop_str(p, " hi=");
    p = bs_dlistpop_hex32(p, s_hd.scan_hi);
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
}
/* Per-group install guard, same reason as the sibling groups: a shared guard would let the
 * second group to arm skip installation and never print its own summary. */
static void bs_hd_alarm(int sig, siginfo_t* info, void* ctx) {
    bs_hd_summary();
    if (s_hd_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_hd_prev_alarm.sa_sigaction) {
            s_hd_prev_alarm.sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (s_hd_prev_alarm.sa_handler == SIG_IGN) {
        return;
    }
    _exit(128 + sig);
}
static void hd_ensure_alarm(void) {
    struct sigaction sa;
    if (__atomic_exchange_n(&s_hd_alarm_installed, 1, __ATOMIC_ACQ_REL)) return;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_hd_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_hd_prev_alarm);
}

static void sample_handdraw(X86Cpu* cpu, uint32_t target_vma) {
    static __thread int s_in_injected_call = 0;
    unsigned long swap;
    uint32_t hits[BS_HD_MAX_HITS];
    int rules[BS_HD_MAX_HITS];       /* 0 = rule=slot0, 1 = rule=known */
    unsigned long nhits = 0ul, i;
    uint32_t hi;
    (void)target_vma;

    if (s_in_injected_call) return;
    swap = (unsigned long)g_bs_swap_count;
    if (swap < BS_HD_TRIGGER) return;
    if (s_hd.fired) return;
    s_hd.fired = 1;                 /* one pass per boot, whatever it finds */

    hd_ensure_alarm();

    /* ---- Step 1: ONE pass over the WHOLE live heap, classifying structurally ----
     * Two earlier defects are corrected here.
     * (a) The first version scanned for the literal word 0x1b063c0 -- the base class's OWN
     *     table, which no live object carries. That is why it found nothing; the test is now
     *     structural (see the rules below).
     * (b) The second version kept that structural test but still capped the pass at 64 MB from
     *     0x04000000. The live UI objects in this build sit around 0x15xxxxxx-0x16xxxxxx (P12
     *     captured the flow objects at 0x15b03980, 0x163c58e0) and heap_top reached 0x283726e0
     *     in P20 -- so the cap could not see them and hits=0 was a WINDOW ARTIFACT, not a
     *     finding. The pass now runs to heap_top, in 4-byte steps, once.
     * The elapsed time is reported on the TOTAL line as ms= so the cost of the full pass is
     * measured rather than assumed; if it ever proves too slow at swap 1200, that shows up as a
     * number in the log and is not silently re-capped here.
     *
     * Classification, applied to each word that looks like a vtable pointer (dereferenced ONE
     * level, both reads arena-checked first):
     *   rule=slot0  d32(V) == 0x6ed29c          -- V declares Display (or inherits it)
     *   rule=known  V is one of the two recorded derived tables
     * The scan stops COLLECTING at BS_HD_MAX_HITS but keeps walking the heap, so a run still
     * reports the true search extent; only the kept addresses are capped. */
    hi = g_x86_arena.heap_top;
    if ((uint64_t)hi > (uint64_t)g_x86_arena.size) hi = (uint32_t)g_x86_arena.size;
    {
        struct timespec ts0, ts1;
        (void)clock_gettime(CLOCK_MONOTONIC, &ts0);
        if (hi > BS_HD_HEAP_LO) {
        uint64_t avail = ((uint64_t)hi - (uint64_t)BS_HD_HEAP_LO) / 4u;
        unsigned long n = (unsigned long)avail;
        for (i = 0ul; i < n; ++i) {
            const uint32_t addr = BS_HD_HEAP_LO + (uint32_t)(i * 4ul);
            const uint32_t vt = MEM32(addr);
            uint32_t s0;
            int matched = 0, is_known = 0;
            if (vt < 0x1000u || (uint64_t)vt + 4u > (uint64_t)g_x86_arena.size) continue;
            if (vt == BS_HD_KNOWN_A || vt == BS_HD_KNOWN_B) { matched = 1; is_known = 1; }
            else {
                s0 = MEM32(vt);
                if (s0 == BS_HD_DISPLAY) matched = 1;
            }
            if (!matched) continue;
            /* Keep collecting only up to the cap, but DO NOT stop walking: the pass always
             * covers the whole heap, so the reported time is the real cost of the real scan. */
            if (nhits < (unsigned long)BS_HD_MAX_HITS) {
                hits[nhits] = addr;
                rules[nhits] = is_known;
                nhits++;
            }
            s_hd.matched++;
        }
        }
        (void)clock_gettime(CLOCK_MONOTONIC, &ts1);
        s_hd.scan_ms = (unsigned long)(((long long)ts1.tv_sec - (long long)ts0.tv_sec) * 1000ll
                        + ((long long)ts1.tv_nsec - (long long)ts0.tv_nsec) / 1000000ll);
        s_hd.scan_lo = BS_HD_HEAP_LO;
        s_hd.scan_hi = hi;
    }
    s_hd.hits = nhits;

    for (i = 0ul; i < nhits; ++i) {
        const uint32_t obj = hits[i];
        const int rule = rules[i];
        uint32_t vt, target, r, frame_esp;
        char buf[224]; char* p = buf;

        /* ---- re-validate the hit: it may have been freed/recycled since the scan ---- */
        if (obj < 0x1000u || (uint64_t)obj + (uint64_t)BS_HD_RENDERER + 4u > (uint64_t)g_x86_arena.size)
            continue;
        vt = MEM32(obj);
        /* The call target differs by rule: for rule=slot0 the vtable's slot 0 IS Display;
         * for rule=known slot 0 is a destructor and Display lives at +0x78 instead. Calling
         * the destructor would be a real fault, so the target is chosen, never assumed. */
        if (rule == 0) {
            if (hd_rd(vt) != BS_HD_DISPLAY) continue;   /* re-check after the scan */
            target = vt;                                /* x86_call(d32(obj)==vt, obj) */
        } else {
            if (vt != BS_HD_KNOWN_A && vt != BS_HD_KNOWN_B) continue;
            target = hd_rd(vt + BS_HD_RENDERER);        /* the table's +0x78 slot */
            if (target < 0x1000u || (uint64_t)target + 4u > (uint64_t)g_x86_arena.size) continue;
        }

        /* ---- Step 2: the +0x78 guard the body lacks ---- */
        r = hd_rd(obj + BS_HD_RENDERER);
        if (r < 0x1000u || (uint64_t)r + 4u > (uint64_t)g_x86_arena.size) {
            p = bs_dlistpop_str(p, "[hd#] skip n=");
            p = bs_dlistpop_u64(p, (unsigned long long)(i + 1ul));
            p = bs_dlistpop_str(p, " obj=");
            p = bs_dlistpop_hex32(p, obj);
            p = bs_dlistpop_str(p, " r=");
            p = bs_dlistpop_hex32(p, r);
            p = bs_dlistpop_str(p, rule ? " rule=known" : " rule=slot0");
            p = bs_dlistpop_str(p, " reason=null-renderer\n");
            (void)!write(2, buf, (size_t)(p - buf));
            s_hd.skipped++;
            continue;
        }

        /* ---- Step 3: call Display(obj) through the P12 injection path ---- */
        frame_esp = cpu->esp - 16u;
        if (frame_esp < 0x1000u || frame_esp > g_x86_arena.stack_top) {
            s_hd.faulted++;
            continue;
        }
        {
            uint32_t ret_eax;
            const X86Cpu saved = *cpu;
            char after[160]; char* q = after;
            MEM32(frame_esp)      = 0xdead0003u;   /* sentinel return, distinct from siblings */
            MEM32(frame_esp + 4u) = obj;           /* Display(this) */
            MEM32(frame_esp + 8u) = 0u;            /* placeholder context arg */
            MEM32(frame_esp + 12u) = 0u;
            cpu->esp = frame_esp;
            cpu->eip = 0u;
            s_in_injected_call = 1;
            x86_call(cpu, target);
            s_in_injected_call = 0;
            ret_eax = (uint32_t)cpu->eax;
            *cpu = saved;   /* transparent: restore ESP/regs/flags after the injected call */

            q = bs_dlistpop_str(q, "[hd#] draw n=");
            q = bs_dlistpop_u64(q, (unsigned long long)(i + 1ul));
            q = bs_dlistpop_str(q, " obj=");
            q = bs_dlistpop_hex32(q, obj);
            q = bs_dlistpop_str(q, " r=");
            q = bs_dlistpop_hex32(q, r);
            q = bs_dlistpop_str(q, rule ? " rule=known" : " rule=slot0");
            q = bs_dlistpop_str(q, " eax=");
            q = bs_dlistpop_hex32(q, ret_eax);
            *q++ = '\n';
            (void)!write(2, after, (size_t)(q - after));
        }
        s_hd.drawn++;
    }
}
/* ---- P26 BS_OBJVP=1: census live characters by vptr class ----------------------------
 * P25 named the tables; P22's objects matched the SPRITE tables. Nobody has counted
 * whether any GFxGenericCharacter exists at all -- and that is the class whose Display is
 * real (0x6ed29c). This is a CENSUS: it calls nothing, it only counts and samples.
 *
 * The five tables, as named by P25:
 *   0x1b06348  GFxGenericCharacter  (the class whose Display is real -- the one in question)
 *   0x1b07548  GFxSprite           0x1b07708  GFxSprite (secondary)
 *   0x1b0771c  GFxSprite (secondary)          0x1b08238  an edit-text character
 * Note 0x1b06348 is the table the P11/P12 work first flagged; 0x1b063c0 (the base 0x6ed29c
 * table P22 scanned for) is deliberately NOT one of the five -- see the report.
 *
 * One pass over [0x04000000, heap_top), 4-byte steps, at swap 1200, once. This is the same
 * window BS_HANDDRAW settled on after two rounds: the live UI objects sit around
 * 0x15xxxxxx-0x16xxxxxx and heap_top reached 0x283726e0, so any shorter window is a
 * window artifact rather than a census.
 *
 * Counts are UNCAPPED; only the kept ADDRESSES stop at 3 per class. So a class with 400
 * instances reports 400 and prints 3 of them.
 *
 * Read-only: one MEM32 per step, plus the two field reads per kept address. No guest field
 * is written, no guest function is called.
 */
#define BS_OV_N5   5
static const uint32_t k_ov_tbl[BS_OV_N5] = {
    0x1b06348u, 0x1b07548u, 0x1b07708u, 0x1b0771cu, 0x1b08238u
};
#define BS_OV_HEAP_LO  0x04000000u
#define BS_OV_TRIGGER  1200ul
enum { BS_OV_KEEP = 3 };

struct bs_ov_state {
    unsigned long count[BS_OV_N5];       /* uncapped per-class counts */
    uint32_t kept[BS_OV_N5][BS_OV_KEEP]; /* first 3 addresses per class, 0 = empty */
    unsigned long scan_ms;
    uint32_t scan_lo, scan_hi;
    int fired;
};
static struct bs_ov_state s_ov;
static volatile int s_ov_alarm_installed = 0;
static struct sigaction s_ov_prev_alarm;
static void bs_ov_summary(void) {
    char buf[256]; char* p = buf;
    p = bs_dlistpop_str(p, "[ovp#] TOTAL t63=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_ov.count[0]);
    p = bs_dlistpop_str(p, " t7548=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_ov.count[1]);
    p = bs_dlistpop_str(p, " t7708=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_ov.count[2]);
    p = bs_dlistpop_str(p, " t771c=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_ov.count[3]);
    p = bs_dlistpop_str(p, " t8238=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_ov.count[4]);
    p = bs_dlistpop_str(p, " ms=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_ov.scan_ms);
    p = bs_dlistpop_str(p, " lo=");
    p = bs_dlistpop_hex32(p, s_ov.scan_lo);
    p = bs_dlistpop_str(p, " hi=");
    p = bs_dlistpop_hex32(p, s_ov.scan_hi);
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
}
/* Per-group install guard, same reason as the sibling groups. */
static void bs_ov_alarm(int sig, siginfo_t* info, void* ctx) {
    bs_ov_summary();
    if (s_ov_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_ov_prev_alarm.sa_sigaction) {
            s_ov_prev_alarm.sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (s_ov_prev_alarm.sa_handler == SIG_IGN) {
        return;
    }
    _exit(128 + sig);
}
static void ov_ensure_alarm(void) {
    struct sigaction sa;
    if (__atomic_exchange_n(&s_ov_alarm_installed, 1, __ATOMIC_ACQ_REL)) return;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_ov_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_ov_prev_alarm);
}

static void sample_objvp(X86Cpu* cpu, uint32_t target_vma) {
    unsigned long swap;
    uint32_t hi;
    (void)target_vma;
    (void)cpu;

    swap = (unsigned long)g_bs_swap_count;
    if (swap < BS_OV_TRIGGER) return;
    if (s_ov.fired) return;
    s_ov.fired = 1;                 /* one pass per boot */

    ov_ensure_alarm();

    hi = g_x86_arena.heap_top;
    if ((uint64_t)hi > (uint64_t)g_x86_arena.size) hi = (uint32_t)g_x86_arena.size;
    s_ov.scan_lo = BS_OV_HEAP_LO;
    s_ov.scan_hi = hi;
    {
        struct timespec ts0, ts1;
        (void)clock_gettime(CLOCK_MONOTONIC, &ts0);
        if (hi > BS_OV_HEAP_LO) {
            const uint64_t avail = ((uint64_t)hi - (uint64_t)BS_OV_HEAP_LO) / 4u;
            const unsigned long n = (unsigned long)avail;
            unsigned long i;
            for (i = 0ul; i < n; ++i) {
                const uint32_t addr = BS_OV_HEAP_LO + (uint32_t)(i * 4ul);
                const uint32_t w = MEM32(addr);
                int k;
                /* A vtable pointer must be inside the arena to be worth testing. */
                if (w < 0x1000u) continue;
                for (k = 0; k < BS_OV_N5; ++k) {
                    if (w != k_ov_tbl[k]) continue;
                    /* Uncapped count; addresses capped at BS_OV_KEEP. */
                    if (s_ov.count[k] < (unsigned long)BS_OV_KEEP)
                        s_ov.kept[k][s_ov.count[k]] = addr;
                    s_ov.count[k]++;
                    break;
                }
            }
        }
        (void)clock_gettime(CLOCK_MONOTONIC, &ts1);
        s_ov.scan_ms = (unsigned long)(((long long)ts1.tv_sec - (long long)ts0.tv_sec) * 1000ll
                        + ((long long)ts1.tv_nsec - (long long)ts0.tv_nsec) / 1000000ll);
    }

    /* Step 2: one line per kept object, with w0 and w78 read fresh. */
    {
        int k;
        for (k = 0; k < BS_OV_N5; ++k) {
            unsigned long j;
            for (j = 0ul; j < s_ov.count[k] && j < (unsigned long)BS_OV_KEEP; ++j) {
                const uint32_t obj = s_ov.kept[k][j];
                uint32_t w0 = 0u, w78 = 0u;
                char lb[160]; char* q = lb;

                /* Re-validate: the slot may have moved since the scan step saw it. */
                if (obj >= 0x1000u &&
                    (uint64_t)obj + 0x7cu <= (uint64_t)g_x86_arena.size) {
                    w0 = MEM32(obj);
                    w78 = MEM32(obj + 0x78u);
                }
                q = bs_dlistpop_str(q, "[ovp#] tbl=");
                q = bs_dlistpop_hex32(q, k_ov_tbl[k]);
                q = bs_dlistpop_str(q, " n=");
                q = bs_dlistpop_u64(q, (unsigned long long)(j + 1ul));
                q = bs_dlistpop_str(q, " obj=");
                q = bs_dlistpop_hex32(q, obj);
                q = bs_dlistpop_str(q, " w0=");
                q = bs_dlistpop_hex32(q, w0);
                q = bs_dlistpop_str(q, " w78=");
                q = bs_dlistpop_hex32(q, w78);
                *q++ = '\n';
                (void)!write(2, lb, (size_t)(q - lb));
            }
        }
    }
}
/* ---- P28 BS_GENDRAW=1: call Display on live GFxGenericCharacter objects ---------------
 * P26 counted TWO live objects carrying vptr 0x1b06348 (GFxGenericCharacter) whose +0x78
 * holds heap pointers -- exactly what Display's body dereferences. This group calls Display
 * on them, once each, and the next plan compares the frame.
 *
 * Display 0x6ed29c, disassembled:
 *   6ed2a2: movl 0x8(%ebp), %edx     ; this
 *   6ed2a5: movl 0x78(%edx), %eax    ; eax = this->+0x78   (the renderer)
 *   6ed2a8: movl (%eax), %ecx        ; renderer->vptr      <- NO NULL TEST
 *   6ed2b8: calll *0x14(%ecx)        ; renderer->vptr[+0x14]
 * A bad +0x78 therefore faults INSIDE the callee, which is why the probe checks it first
 * and skips with a diagnostic instead of handing the guest a crash.
 *
 * THE TARGET IS A CONSTANT, NOT A SLOT READ. Display is slot 30 (+0x78) of vtable
 * 0x1b06348 -- verified by reading the file: d32(0x1b06348 + 0x78) == 0x6ed29c. It is NOT
 * slot 0: slot 0 is 0x006ed184, the GFxGenericCharacter destructor. Note the coincidence
 * worth keeping straight: +0x78 is BOTH the slot index where this class's Display lives AND
 * the OBJECT offset holding the renderer pointer. They are unrelated uses of the same
 * number, so the call target is written as the constant 0x6ed29c rather than derived from
 * the vtable at +0x78 -- deriving it would work today by accident and break if the class
 * layout changed.
 *
 * Injection: the P12 path (sample_notify_injection) -- a frame below cpu->esp, x86_call,
 * then *cpu = saved. this = obj, arg2 = 0 (a placeholder for GFxDisplayContext&; the body
 * forwards it to renderer->vptr[+0x14], so a renderer that dereferences it will fault -- a
 * legitimate finding, reported not hidden).
 *
 * Addresses from a previous boot will NOT match: this scans fresh every run.
 * Read-only apart from the injected call, which restores the saved cpu afterwards.
 */
#define BS_GD_VPTR     0x1b06348u   /* GFxGenericCharacter (P25/P26) */
#define BS_GD_DISPLAY  0x6ed29cu    /* Display, slot 30 of that table -- called directly */
#define BS_GD_RENDERER 0x78u
#define BS_GD_HEAP_LO  0x04000000u
#define BS_GD_TRIGGER  1200ul
enum { BS_GD_MAX = 8 };

struct bs_gd_state {
    unsigned long hits;
    unsigned long drawn;
    unsigned long skipped;
    uint32_t obj0;
    uint32_t eax0;
    int fired;
};
static struct bs_gd_state s_gd;
static volatile int s_gd_alarm_installed = 0;
static struct sigaction s_gd_prev_alarm;
static uint32_t gd_rd(uint32_t p) {
    return (p >= 0x1000u && (uint64_t)p + 4u <= (uint64_t)g_x86_arena.size) ? MEM32(p) : 0u;
}
static void bs_gd_summary(void) {
    char buf[192]; char* p = buf;
    p = bs_dlistpop_str(p, "[gdw#] TOTAL hits=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_gd.hits);
    p = bs_dlistpop_str(p, " drawn=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_gd.drawn);
    p = bs_dlistpop_str(p, " skipped=");
    p = bs_dlistpop_u64(p, (unsigned long long)s_gd.skipped);
    p = bs_dlistpop_str(p, " obj0=");
    p = bs_dlistpop_hex32(p, s_gd.obj0);
    p = bs_dlistpop_str(p, " eax0=");
    p = bs_dlistpop_hex32(p, s_gd.eax0);
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
}
/* Per-group install guard, same reason as the sibling groups. */
static void bs_gd_alarm(int sig, siginfo_t* info, void* ctx) {
    bs_gd_summary();
    if (s_gd_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_gd_prev_alarm.sa_sigaction) {
            s_gd_prev_alarm.sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (s_gd_prev_alarm.sa_handler == SIG_IGN) {
        return;
    }
    _exit(128 + sig);
}
static void gd_ensure_alarm(void) {
    struct sigaction sa;
    if (__atomic_exchange_n(&s_gd_alarm_installed, 1, __ATOMIC_ACQ_REL)) return;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_gd_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_gd_prev_alarm);
}

static void sample_gendraw(X86Cpu* cpu, uint32_t target_vma) {
    static __thread int s_in_injected_call = 0;
    uint32_t hits[BS_GD_MAX];
    unsigned long nhits = 0ul, i;
    uint32_t hi;
    (void)target_vma;

    if (s_in_injected_call) return;
    if ((unsigned long)g_bs_swap_count < BS_GD_TRIGGER) return;
    if (s_gd.fired) return;
    s_gd.fired = 1;                 /* one pass per boot */

    gd_ensure_alarm();

    /* ---- Step 1: one pass over the whole live heap for the GFxGenericCharacter vptr ---- */
    hi = g_x86_arena.heap_top;
    if ((uint64_t)hi > (uint64_t)g_x86_arena.size) hi = (uint32_t)g_x86_arena.size;
    if (hi > BS_GD_HEAP_LO) {
        const unsigned long n = (unsigned long)(((uint64_t)hi - (uint64_t)BS_GD_HEAP_LO) / 4u);
        for (i = 0ul; i < n && nhits < (unsigned long)BS_GD_MAX; ++i) {
            const uint32_t addr = BS_GD_HEAP_LO + (uint32_t)(i * 4ul);
            if (MEM32(addr) == BS_GD_VPTR) hits[nhits++] = addr;
        }
    }
    s_gd.hits = nhits;

    for (i = 0ul; i < nhits; ++i) {
        const uint32_t obj = hits[i];
        uint32_t r, w0, frame_esp;
        char buf[200]; char* p = buf;

        /* Re-validate: still in the arena, and still that vptr. */
        if (obj < 0x1000u ||
            (uint64_t)obj + (uint64_t)BS_GD_RENDERER + 4u > (uint64_t)g_x86_arena.size) continue;
        w0 = MEM32(obj);
        if (w0 != BS_GD_VPTR) continue;

        /* ---- Step 2: the +0x78 guard the body lacks ---- */
        r = gd_rd(obj + BS_GD_RENDERER);
        if (r < 0x1000u || (uint64_t)r + 4u > (uint64_t)g_x86_arena.size) {
            p = bs_dlistpop_str(p, "[gdw#] skip n=");
            p = bs_dlistpop_u64(p, (unsigned long long)(i + 1ul));
            p = bs_dlistpop_str(p, " obj=");
            p = bs_dlistpop_hex32(p, obj);
            p = bs_dlistpop_str(p, " r=");
            p = bs_dlistpop_hex32(p, r);
            p = bs_dlistpop_str(p, " reason=null-renderer\n");
            (void)!write(2, buf, (size_t)(p - buf));
            s_gd.skipped++;
            continue;
        }

        /* ---- Step 3: call Display(obj) -- a constant target, one call per object ---- */
        frame_esp = cpu->esp - 16u;
        if (frame_esp < 0x1000u || frame_esp > g_x86_arena.stack_top) {
            s_gd.skipped++;
            continue;
        }
        {
            uint32_t ret_eax;
            const X86Cpu saved = *cpu;
            char after[160]; char* q = after;
            MEM32(frame_esp)       = 0xdead0004u;   /* sentinel, distinct from siblings */
            MEM32(frame_esp + 4u)  = obj;           /* this */
            MEM32(frame_esp + 8u)  = 0u;            /* arg2: placeholder context */
            MEM32(frame_esp + 12u) = 0u;
            cpu->esp = frame_esp;
            cpu->eip = 0u;
            s_in_injected_call = 1;
            x86_call(cpu, BS_GD_DISPLAY);           /* the constant, not a slot read */
            s_in_injected_call = 0;
            ret_eax = (uint32_t)cpu->eax;
            *cpu = saved;   /* transparent: restore ESP/regs/flags after the injected call */

            q = bs_dlistpop_str(q, "[gdw#] draw n=");
            q = bs_dlistpop_u64(q, (unsigned long long)(i + 1ul));
            q = bs_dlistpop_str(q, " obj=");
            q = bs_dlistpop_hex32(q, obj);
            q = bs_dlistpop_str(q, " r=");
            q = bs_dlistpop_hex32(q, r);
            q = bs_dlistpop_str(q, " eax=");
            q = bs_dlistpop_hex32(q, ret_eax);
            *q++ = '\n';
            (void)!write(2, after, (size_t)(q - after));
            if (s_gd.drawn == 0ul) { s_gd.obj0 = obj; s_gd.eax0 = ret_eax; }
        }
        s_gd.drawn++;
    }
}
/* ---- P33 BS_FXGATE=1: trace the live GFx render gate ----------------------------------
 * The renderer is intact (46/52 real slots) and the viewport calls FGFxEngine::Render. The
 * open question is whether Render runs with ZERO VISIBLE MOVIES (a state bug) or whether the
 * draw is filtered out somewhere below. Counts answer it; this group produces only counts.
 *
 * HOOKS (all four verified to be genuine shard function starts by x86_register):
 *   0x00c08689  the viewport-side function that calls Render twice -- confirmed a function
 *               START: x86_sub_00c08689 opens with push ebp; mov ebp,esp and is registered
 *               at x86_shard_874.c:11806, with x86_call sites to 0x005c903e inside it.
 *               An earlier ruling held this was a mid-body address; it is not, so it is
 *               counted. Render's own count would show the same traffic, but this one
 *               separates 'the viewport ran' from 'Render was reached'.
 *   0x005c903e  FGFxEngine::Render
 *   0x005e7478  DrawIndexedTriList (slot 45)  -- a real body, so its entries mean something
 *   0x005e656a  its inner submit                -- likewise
 *
 * ENGINE GLOBAL: MEM32(0x01a3d5c8) = FGFxEngine. Its per-pass movie arrays live at +0x134
 * with a 0xc stride. +0x134 is a DATA pointer and +0x138 is NUM (the two are read as a
 * pair, not the data pointer reinterpreted), so pass p's count is MEM32(engine+0x138+p*0xc).
 * Only if that pass's data pointer is non-null is the first movie read, and only its +0x38
 * byte -- one movie, one byte, as a visible/hidden marker.
 *
 * Read-only: bounded reads (the engine, up to 8 pass records, one movie header). Counts are
 * uncapped; PRINTS are capped at 10 (render), 5 (viewport) and 5 (dlist/d65) so a long run
 * cannot flood the log while the totals stay exact.
 */
#define BS_FG_VP     0x00c08689u
#define BS_FG_RENDER 0x005c903eu
#define BS_FG_DLIST  0x005e7478u
#define BS_FG_D65    0x005e656au
#define BS_FG_ENGINE 0x01a3d5c8u
#define BS_FG_TGFX   0x01a9dc18u
#define BS_FG_TUI    0x01a9dc14u
enum { BS_FG_PASSES = 8, BS_FG_PRT_VP = 5, BS_FG_PRT_RENDER = 10, BS_FG_PRT_DEEP = 5 };

/* Counts are uncapped; the print caps are applied against these same counters (n = the value
 * the increment returned), so no separate 'printed' bookkeeping is needed. */
static unsigned long s_fg_vp, s_fg_render, s_fg_dlist, s_fg_d65;
static volatile int s_fg_alarm_installed = 0;
static struct sigaction s_fg_prev_alarm;

static void bs_fg_summary(void) {
    char buf[160]; char* p = buf;
    p = bs_dlistpop_str(p, "[fg#] TOTAL render=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_fg_render, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " dlist=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_fg_dlist, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " d65=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_fg_d65, __ATOMIC_RELAXED));
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
}
/* Per-group install guard: a shared guard would let the second group to arm skip install
 * and never print its own summary. */
static void bs_fg_alarm(int sig, siginfo_t* info, void* ctx) {
    bs_fg_summary();
    if (s_fg_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_fg_prev_alarm.sa_sigaction) { s_fg_prev_alarm.sa_sigaction(sig, info, ctx); return; }
    } else if (s_fg_prev_alarm.sa_handler == SIG_IGN) {
        return;
    }
    _exit(128 + sig);
}
static void fg_ensure_alarm(void) {
    struct sigaction sa;
    if (__atomic_exchange_n(&s_fg_alarm_installed, 1, __ATOMIC_ACQ_REL)) return;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_fg_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_fg_prev_alarm);
}
/* ---- P34 BS_PGATE=1: the engine-init player gate, sequence tick, and throw order --------
 * P33 showed FGFxEngine::Render runs 5,078 times and draws nothing: the renderer is starved.
 * This group asks why nothing is pushed into it -- does UGameEngine::Init run, what does its
 * player gate read, does the sequence tick at all, and when does the first C++ throw land.
 *
 * HOOKS (all verified x86_register starts):
 *   0x00b02678  UGameEngine::Init          (shard 805:6122)
 *   0x00c25642  the sequence tick          (shard 880:12124)
 *   0x00c25722  USeqEvent_SequenceActivated (shard 880:12125)
 *   0x01404cc6  ___cxa_throw import stub   -- the WIRED one: recomp_register -> thunk_cxa_throw
 *               (thunk_bridge.c:5774). build/import_map.tsv also lists 0x01a55d74 for the same
 *               name, but that VMA has no thunk, no stub and no caller anywhere in src/, so it
 *               is not the stub the guest actually enters; hooking it would count nothing.
 *
 * THE PLAYER GATE: obj = MEM32(0x1c543e0); gate = obj ? MEM8(obj+0x114) : 0xFF. The 0xFF on a
 * null object is a distinct value, not a zero, so 'no object' cannot be confused with 'gate
 * byte was zero'. obj is bounds-checked through MEM8's own arena before the byte is read.
 *
 * GamePlayers: gpn = MEM32(MEM32(0x1a3d5a4)+0x1b4), read as SIGNED (the gate compares with
 * jle). The engine pointer is null-checked and bounds-checked before the +0x1b4 read; a
 * missing engine prints gpn=-1 rather than dereferencing 0x1b4.
 *
 * THE THROW ORDER: at the import stub's entry cpu->esp points at the return address the guest
 * call pushed, so MEM32(cpu->esp) is the callsite. Read before anything touches the stack.
 *
 * Read-only. Counts uncapped; prints capped (init 3, throws 3). No guest state is written.
 */
#define BS_PG_INIT    0x00b02678u
#define BS_PG_SEQT    0x00c25642u
#define BS_PG_SEQE    0x00c25722u
#define BS_PG_THROW   0x01404cc6u
#define BS_PG_GATE    0x01c543e0u
#define BS_PG_ENGINE  0x01a3d5a4u
enum { BS_PG_PRT_INIT = 3, BS_PG_PRT_THROW = 3 };

static unsigned long s_pg_init, s_pg_seqt, s_pg_seqe, s_pg_throw;
static volatile int s_pg_alarm_installed = 0;
static struct sigaction s_pg_prev_alarm;
static int pg_ok(uint32_t p, uint32_t n) {
    return p >= 0x1000u && (uint64_t)p + (uint64_t)n <= (uint64_t)g_x86_arena.size;
}
static void bs_pg_summary(void) {
    char buf[160]; char* p = buf;
    p = bs_dlistpop_str(p, "[pg#] TOTAL init=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_pg_init, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " seqtick=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_pg_seqt, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " seqevent=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_pg_seqe, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " throws=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_pg_throw, __ATOMIC_RELAXED));
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
}
/* Per-group install guard: a shared guard would let the second group to arm skip install
 * and never print its own summary. */
static void bs_pg_alarm(int sig, siginfo_t* info, void* ctx) {
    bs_pg_summary();
    if (s_pg_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_pg_prev_alarm.sa_sigaction) { s_pg_prev_alarm.sa_sigaction(sig, info, ctx); return; }
    } else if (s_pg_prev_alarm.sa_handler == SIG_IGN) {
        return;
    }
    _exit(128 + sig);
}
static void pg_ensure_alarm(void) {
    struct sigaction sa;
    if (__atomic_exchange_n(&s_pg_alarm_installed, 1, __ATOMIC_ACQ_REL)) return;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_pg_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_pg_prev_alarm);
}
/* ---- P36 BS_SEQARR=1: does a USeqEvent_SequenceActivated object exist at run time? ------
 * P35 established the class exists, is registered twice, and that construction is
 * name-resolved (no e8 trace), with the activation slot unidentified. The only question text
 * can still answer is whether an INSTANCE exists. This is a census: no calls, no writes.
 *
 * THE TWO VPTRS:
 *   0x1a9f6a0  __ZTV17USeqEvent_SequenceActivated  (the event class)
 *   0x1b34858  __ZTV10USequence                    (the base sequence class)
 *
 * DO NOT SCAN FOR 0x1a9f780. That address is the __ZTI (typeinfo) object, and it sits at
 * SLOT 1 of the event vtable -- verified by reading the file: __ZTV 0x1a9f6a0 holds
 * [0x00000000, 0x01a9f780, 0x00c41b7a, ...]. So 0x1a9f780 occurs in every vtable's memory,
 * and a scan for it would count vtable bytes as if they were objects. Slot 0 of the event
 * vtable is legitimately NULL (the class declares no method at slot 0); the rest of the table
 * holds real code, so the table is live -- only its first entry is zero.
 *
 * One pass over [0x04000000, heap_top) at swaps 300 and 1200, each once, 4-byte steps.
 * Counts are UNCAPPED; the kept addresses stop at 4 per class per checkpoint. Every kept
 * object is re-validated in the arena before its words are read.
 *
 * Read-only: one MEM32 per step plus two field reads per kept object.
 */
#define BS_SQ_EVT   0x1a9f6a0u   /* __ZTV of the event class -- NOT 0x1a9f780 (that is __ZTI) */
#define BS_SQ_SEQ   0x1b34858u   /* __ZTV of USequence */
#define BS_SQ_LO    0x04000000u
enum { BS_SQ_KEEP = 4, BS_SQ_CPS = 2 };
static const unsigned long k_sq_cp[BS_SQ_CPS] = { 300ul, 1200ul };

struct bs_sq_state {
    unsigned long evt[BS_SQ_CPS];        /* uncapped counts per checkpoint */
    unsigned long seq[BS_SQ_CPS];
    uint32_t evt_at[BS_SQ_CPS][BS_SQ_KEEP];
    uint32_t seq_at[BS_SQ_CPS][BS_SQ_KEEP];
    unsigned long ms[BS_SQ_CPS];
    int done;                            /* index of the next checkpoint to take */
    int fired;
};
static struct bs_sq_state s_sq;
static volatile int s_sq_alarm_installed = 0;
static struct sigaction s_sq_prev_alarm;
static int sq_ok(uint32_t p, uint32_t n) {
    return p >= 0x1000u && (uint64_t)p + (uint64_t)n <= (uint64_t)g_x86_arena.size;
}
static void bs_sq_summary(void) {
    char buf[224]; char* p = buf;
    p = bs_dlistpop_str(p, "[sq#] TOTAL swap300 evt=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_sq.evt[0], __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " seq=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_sq.seq[0], __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " swap1200 evt=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_sq.evt[1], __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " seq=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_sq.seq[1], __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " ms=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_sq.ms[0], __ATOMIC_RELAXED)
                          + __atomic_load_n(&s_sq.ms[1], __ATOMIC_RELAXED));
    /* How many checkpoints actually RAN. Without this, a run that ended before swap 300 and a
     * run that scanned and found nothing would both report zeros and read identically. */
    p = bs_dlistpop_str(p, " cps=");
    p = bs_dlistpop_u64(p, (unsigned long long)__atomic_load_n(&s_sq.done, __ATOMIC_RELAXED));
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
}
/* Per-group install guard: a shared guard would let the second group to arm skip install
 * and never print its own summary. */
static void bs_sq_alarm(int sig, siginfo_t* info, void* ctx) {
    bs_sq_summary();
    if (s_sq_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_sq_prev_alarm.sa_sigaction) { s_sq_prev_alarm.sa_sigaction(sig, info, ctx); return; }
    } else if (s_sq_prev_alarm.sa_handler == SIG_IGN) {
        return;
    }
    _exit(128 + sig);
}
static void sq_ensure_alarm(void) {
    struct sigaction sa;
    if (__atomic_exchange_n(&s_sq_alarm_installed, 1, __ATOMIC_ACQ_REL)) return;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_sq_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_sq_prev_alarm);
}
/* ---- P38 BS_MOVIELIST=1: read the real FGFxEngine's movie list ---------------------------
 * P33 read a GLOBAL (0x1a3d5c8) as if it were the FGFxEngine and printed its per-pass numbers.
 * That global turned out to be a __cstring pointer, so those 'pass counts' were bytes of a
 * string literal -- a measurement that looked like data and was not. This group takes `this`
 * from FGFxEngine::Render's OWN ARGUMENT instead.
 *
 * READING `this`. Render 0x005c903e is cdecl: at the x86_call boundary no push has happened
 * yet, so [esp] is the return address the caller pushed and the first argument is at [esp+4].
 * That is read ONCE, at entry, before anything else touches the stack.
 *
 * THE PASS RECORD at this+0x134+p*0xc is read as a TArray TRIPLE:
 *   +0x00 data   +0x04 num   +0x08 max
 * The brief's earlier note called +0x134 data and +0x138 num -- for pass p those are exactly
 * +0x134+p*0xc+0 and +4, so the two descriptions agree; all three words are now printed so a
 * triple can be recognised as a triple rather than guessed at.
 *
 * SANITY: if data does not look like an in-arena pointer, or num exceeds max, or max is
 * implausible, the line says so (sane=0) instead of presenting the numbers as counts. That is
 * the failure mode that produced the P33 misreading, so it is checked rather than trusted.
 *
 * Also counted so the modal-arm difference is measurable in ONE run: MovieStart 0x005d6274,
 * MovieAdvanceTick 0x005d6a2e, and DrawIndexedTriList 0x005e7478.
 *
 * Read-only; every read is arena-checked; counts uncapped, prints capped.
 */
#define BS_ML_RENDER 0x005c903eu
#define BS_ML_START  0x005d6274u
#define BS_ML_ADV    0x005d6a2eu
#define BS_ML_DLIST  0x005e7478u
enum { BS_ML_PASSES = 8, BS_ML_PRT_RENDER = 1, BS_ML_PRT_MOVIE = 3 };

static unsigned long s_ml_render, s_ml_start, s_ml_adv, s_ml_dlist;
static void ml_dump_passes(unsigned long n, uint32_t self);   /* defined after the sampler */
static volatile int s_ml_alarm_installed = 0;
static struct sigaction s_ml_prev_alarm;
static int ml_ok(uint32_t p, uint32_t n) {
    return p >= 0x1000u && (uint64_t)p + (uint64_t)n <= (uint64_t)g_x86_arena.size;
}
static void bs_ml_summary(void) {
    char buf[160]; char* p = buf;
    p = bs_dlistpop_str(p, "[ml#] TOTAL render=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_ml_render, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " start=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_ml_start, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " adv=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_ml_adv, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " dlist=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_ml_dlist, __ATOMIC_RELAXED));
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
}
/* Per-group install guard: a shared guard would let the second group to arm skip install
 * and never print its own summary. */
static void bs_ml_alarm(int sig, siginfo_t* info, void* ctx) {
    bs_ml_summary();
    if (s_ml_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_ml_prev_alarm.sa_sigaction) { s_ml_prev_alarm.sa_sigaction(sig, info, ctx); return; }
    } else if (s_ml_prev_alarm.sa_handler == SIG_IGN) {
        return;
    }
    _exit(128 + sig);
}
static void ml_ensure_alarm(void) {
    struct sigaction sa;
    if (__atomic_exchange_n(&s_ml_alarm_installed, 1, __ATOMIC_ACQ_REL)) return;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_ml_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_ml_prev_alarm);
}
/* ---- P41 BS_RHI3=1: count the three RHI draw wrappers and DrawIndexedTriList --------------
 * P40 showed the modal arm paints real pixels (mean 60.9, var 7152) while DrawIndexedTriList
 * is 0 in BOTH arms -- so the modal's pixels do not go through that entry. P29 found geometry
 * flowing through three RHI wrappers; counting them here identifies which wrapper the modal
 * route actually uses: the one that grows in the modal arm is the route.
 *
 * THE ADDRESSES ARE FUNCTION STARTS, not return addresses. P29 printed 0xa4048 / 0xa411e /
 * 0xa4485, which are return addresses INSIDE these wrappers; hooking those would have produced
 * silent zeros. Verified against x86_register:
 *   0x000a3fa6  x86_sub_000a3fa6  (x86_shard_052.c:6084)
 *   0x000a40ba  x86_sub_000a40ba  (x86_shard_052.c:6086)
 *   0x000a43d2  x86_sub_000a43d2  (x86_shard_052.c:6093)
 *   0x005e7478  x86_sub_005e7478  DrawIndexedTriList (x86_shard_363.c:7692)
 *
 * All four are x86_call targets, so bs_diag_on_call sees them directly -- no injection and no
 * per-event print is needed. Counts only, none capped, so a TOTAL is exact even on a long run.
 * Reading a counter is one atomic add; the unset path is one integer compare.
 */
#define BS_R3_A3FA6  0x000a3fa6u
#define BS_R3_A40BA  0x000a40bau
#define BS_R3_A43D2  0x000a43d2u
#define BS_R3_DLIST  0x005e7478u

static unsigned long s_r3_a3fa6, s_r3_a40ba, s_r3_a43d2, s_r3_dlist;
static volatile int s_r3_alarm_installed = 0;
static struct sigaction s_r3_prev_alarm;
static void bs_r3_summary(void) {
    char buf[160]; char* p = buf;
    p = bs_dlistpop_str(p, "[r3#] TOTAL a3fa6=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_r3_a3fa6, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " a40ba=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_r3_a40ba, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " a43d2=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_r3_a43d2, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " dlist=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_r3_dlist, __ATOMIC_RELAXED));
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
}
/* Per-group install guard: a shared guard would let the second group to arm skip install
 * and never print its own summary. */
static void bs_r3_alarm(int sig, siginfo_t* info, void* ctx) {
    bs_r3_summary();
    if (s_r3_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_r3_prev_alarm.sa_sigaction) { s_r3_prev_alarm.sa_sigaction(sig, info, ctx); return; }
    } else if (s_r3_prev_alarm.sa_handler == SIG_IGN) {
        return;
    }
    _exit(128 + sig);
}
static void r3_ensure_alarm(void) {
    struct sigaction sa;
    if (__atomic_exchange_n(&s_r3_alarm_installed, 1, __ATOMIC_ACQ_REL)) return;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_r3_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_r3_prev_alarm);
}
/* ---- P44 BS_GLDRAW=1: GL state rows AT THE MOMENT OF A DRAW ------------------------------
 * P43 measured the swap-time state and found it identical in both arms, with the scissor box
 * at swap reading 0,95,128,1 (a one-pixel strip). A state that looks like that AT A SWAP may
 * look different WHILE DRAWING, and the enables were never read at all. These rows are taken
 * at the draw-entry call hooks, so they describe the state the draw actually executes under.
 *
 * The row itself comes from bs_gl_state_row() in thunk_bridge.c -- the SAME formatter the swap
 * site uses, so the two sampling points produce directly comparable text in one log.
 *
 * PREFIX [dr#], not [gd#]: [gd#] is already used by the sequence child-update group further
 * down this file, and two unrelated families under one prefix cannot be told apart in a log.
 *
 * Read-only: bs_gl_state_row issues eleven state queries (glGetIntegerv, glGetFloatv and
 * glIsEnabled) and sets nothing. No
 * glGetError is made here or there. Caps: 2 rows per function per run; the entry COUNT is
 * uncapped so the TOTAL is exact.
 */
#define BS_DR_A43D2 0x000a43d2u
#define BS_DR_A40BA 0x000a40bau
#define BS_DR_A3FA6 0x000a3fa6u
#define BS_DR_A4050 0x000a4050u
enum { BS_DR_ROWS = 2 };

extern size_t bs_gl_state_row(char* out, size_t cap);   /* thunk_bridge.c (P44) */

static unsigned long s_dr_count[4];
static const uint32_t k_dr_fn[4] = { BS_DR_A43D2, BS_DR_A40BA, BS_DR_A3FA6, BS_DR_A4050 };

static void sample_gldraw(X86Cpu* cpu, uint32_t target_vma) {
    int slot = -1, i;
    char row[256];
    (void)cpu;

    for (i = 0; i < 4; ++i) { if (target_vma == k_dr_fn[i]) { slot = i; break; } }
    if (slot < 0) return;

    /* Count every entry; print only the first BS_DR_ROWS. The cap is on the PRINT, so it
     * cannot distort any count. */
    {
        unsigned long n = __atomic_add_fetch(&s_dr_count[slot], 1ul, __ATOMIC_RELAXED);
        if (n <= (unsigned long)BS_DR_ROWS) {
            row[0] = '\0';
            (void)bs_gl_state_row(row, sizeof(row));
            fprintf(stderr, "[dr#] fn=0x%08x n=%lu %s\n", target_vma, n, row);
            fflush(stderr);
        }
    }
}


/* ---- P45 BS_VBUF=1: sample a40ba / a3fa6 every 2000th entry, with vertex data -------------
 * Extends the P44 hook rather than adding a parallel one: same two functions of interest, but a
 * deeper cadence and a richer row.
 *
 * P44 sampled only the FIRST entries, which is why 'most draw traffic targets a 1x1 viewport'
 * was true only of first entries. Sampling every 2000th asks whether that viewport PERSISTS,
 * and the vertex readback says what a40ba's first three vertices actually are.
 *
 * Read-only. The readback lives in bs_gl_vertex_row (thunk_bridge.c) and refuses rather than
 * guessing; nothing here binds, maps, or clears a buffer.
 *
 * The counters here are this group's OWN (s_vb_n[]), independent of P44's [dr#] counters: the
 * two groups have different cadences and may be armed independently, so sharing a counter
 * would make 'n=' mean different things depending on which env vars were set. Counts are never
 * capped; only the printing is, at 4 rows per function. */
#define BS_VB_A40BA 0x000a40bau
#define BS_VB_A3FA6 0x000a3fa6u
enum { BS_VB_EVERY = 2000, BS_VB_ROWS = 4 };

extern size_t bs_gl_vertex_row(char* out, size_t cap, int want_verts);   /* thunk_bridge.c (P45) */

static unsigned long s_vb_n[2];   /* 0 = a40ba, 1 = a3fa6 */

static void sample_vbuf(X86Cpu* cpu, uint32_t target_vma) {
    int slot;
    unsigned long n, printed;
    char state[256], vb[384], line[768];
    (void)cpu;

    if (target_vma == BS_VB_A40BA) slot = 0;
    else if (target_vma == BS_VB_A3FA6) slot = 1;
    else return;

    n = __atomic_add_fetch(&s_vb_n[slot], 1ul, __ATOMIC_RELAXED);   /* uncapped count */
    if (n == 0ul || (n % (unsigned long)BS_VB_EVERY) != 0ul) return;
    printed = n / (unsigned long)BS_VB_EVERY;
    if (printed > (unsigned long)BS_VB_ROWS) return;               /* capped PRINTS only */

    state[0] = '\0';
    vb[0] = '\0';
    (void)bs_gl_state_row(state, sizeof(state));
    (void)bs_gl_vertex_row(vb, sizeof(vb), 1);
    snprintf(line, sizeof(line), "[vb#] fn=0x%08x n=%lu %s%s\n", target_vma, n, state, vb);
    fputs(line, stderr);
    fflush(stderr);
}


/* ---- P46 BS_VARR=1: the client-side arrays behind a40ba, every 500th entry ---------------
 * A third sampling cadence over the same 0xa40ba hook: P44 took the first 2 entries, P45 every
 * 2000th, this every 500th -- the denser grid is what catches an array that is repopulated
 * between draws, which a 2000-entry gap would step straight over.
 *
 * The row itself comes from bs_gl_varray_row (thunk_bridge.c), which reads client-side arrays
 * straight out of the guest arena. Nothing here binds, maps or sets state. */
#define BS_VA_FN_A40BA 0x000a40bau
enum { BS_VA_EVERY = 500, BS_VA_ROWS = 4 };

extern size_t bs_gl_varray_row(char* out, size_t cap);   /* thunk_bridge.c (P46) */

static unsigned long s_va_n;

static void sample_varray(X86Cpu* cpu, uint32_t target_vma) {
    unsigned long n, printed;
    char row[640];
    (void)cpu;

    if (target_vma != BS_VA_FN_A40BA) return;

    n = __atomic_add_fetch(&s_va_n, 1ul, __ATOMIC_RELAXED);   /* uncapped count */
    if (n == 0ul || (n % (unsigned long)BS_VA_EVERY) != 0ul) return;
    printed = n / (unsigned long)BS_VA_EVERY;
    if (printed > (unsigned long)BS_VA_ROWS) return;         /* capped PRINTS only */

    row[0] = '\0';
    (void)bs_gl_varray_row(row, sizeof(row));
    fprintf(stderr, "[va#] fn=0x000a40ba n=%lu%s\n", n, row);
    fflush(stderr);
}


/* ---- P50 BS_SAVELOAD=1: who requests the save load, and with what name -------------------
 * FXLoadGameRunnable::Run (0x00f76bde) takes a save name from this+0x4 and falls back to the
 * literal "None" at 0x16eb058 when it is null. The port reports Failed to Load Game, so the
 * question is which caller asks for the load and what name it passes.
 *
 * THE NAME IS AN FString, NOT A C STRING. The data at 0x16eb058, read from the binary, is a
 * TArray triple {data=0, num=0x5c, max=0} followed by inline FOUR-BYTE WIDE chars N,o,n,e.
 * That is UE3 FString: a TArray of wchar_t where one wchar is FOUR bytes. Printing it with %s
 * yields an empty line, because data is null and the text is not narrow. This decodes it
 * properly, and falls back to the inline characters when the data pointer is null.
 *
 * Read-only. EVERY dereference is arena-checked: cpu->esp, this, this+4, this+8, the FString
 * triple and the character data. Nothing is written, no guest function is called.
 *
 * Counts are uncapped; the first 3 entries print, and a TOTAL is emitted from the dispatch path
 * at swap 1200 (the P41 shape) -- the SIGALRM handler has failed to fire here before.
 */
#define BS_SL_RUN      0x00f76bdeu
#define BS_SL_NONE_LIT 0x0016eb058u
enum { BS_SL_PRINT = 3, BS_SL_MAX_CHARS = 96 };

static unsigned long s_sl_count;
static volatile int s_sl_printed = 0;
static int s_saveload = -1;

static int sl_on(void) {
    if (s_saveload < 0) {
        const char* e = getenv("BS_SAVELOAD");
        s_saveload = (e && strcmp(e, "1") == 0) ? 1 : 0;
    }
    return s_saveload;
}
static void sl_total(void) {
    char buf[96];
    int m = snprintf(buf, sizeof(buf), "[sl#] TOTAL run=%lu\n",
                     __atomic_load_n(&s_sl_count, __ATOMIC_RELAXED));
    if (m > 0) (void)!write(2, buf, (size_t)m);
}
static void sl_maybe_total(void) {
    if (__atomic_load_n(&s_sl_printed, __ATOMIC_RELAXED)) return;
    if ((unsigned long)g_bs_swap_count < 1200ul) return;
    if (__atomic_exchange_n(&s_sl_printed, 1, __ATOMIC_ACQ_REL)) return;
    sl_total();
}
static int sl_ok(uint32_t p, uint32_t n) {
    return p >= 0x1000u && (uint64_t)p + (uint64_t)n <= (uint64_t)g_x86_arena.size;
}
/* Decode an FString at str into a printable buffer. Handles BOTH the TArray form
 * {data,num,max} and the INLINE form (data == 0, characters immediately after the triple).
 * One character is FOUR bytes. Returns characters written, excluding the NUL. */
static size_t sl_fstring(uint32_t str, char* out, size_t cap) {
    uint32_t data, num, chars_at, i;
    size_t w = 0u;

    if (cap == 0u) return 0u;
    out[0] = 0;
    if (!sl_ok(str, 12u)) { snprintf(out, cap, "<unreadable>"); return strlen(out); }
    data = MEM32(str);
    num  = MEM32(str + 4u);
    if (data != 0u) {
        if (!sl_ok(data, 4u)) {
            snprintf(out, cap, "<data 0x%08x OOR>", (unsigned)data);
            return strlen(out);
        }
        chars_at = data;
    } else {
        chars_at = str + 12u;   /* inline: the text itself follows the TArray header */
    }
    if (num == 0u || num > 4096u) num = (uint32_t)BS_SL_MAX_CHARS + 1u;
    for (i = 0u; i < num && w + 1u < cap; ++i) {
        uint32_t cp;
        if (!sl_ok(chars_at + i * 4u, 4u)) break;
        cp = MEM32(chars_at + i * 4u);
        if (cp == 0u) break;
        out[w++] = (cp >= 0x20u && cp < 0x7fu) ? (char)cp : '?';
    }
    out[w] = 0;
    return w;
}
static void sample_saveload(X86Cpu* cpu, uint32_t target_vma) {
    uint32_t thisp = 0u, p4 = 0u, p8 = 0u, ret = 0u;
    unsigned long n;
    char name[160];

    if (target_vma != BS_SL_RUN) return;
    if (!sl_on()) return;
    n = __atomic_add_fetch(&s_sl_count, 1ul, __ATOMIC_RELAXED);   /* uncapped */
    sl_maybe_total();
    if (n > (unsigned long)BS_SL_PRINT) return;

    /* cdecl: [esp] is the return address at entry, so this is at [esp+4]. */
    if (cpu && sl_ok(cpu->esp, 8u)) {
        ret = MEM32(cpu->esp);
        thisp = MEM32(cpu->esp + 4u);
    }
    if (sl_ok(thisp, 12u)) {
        p4 = MEM32(thisp + 4u);
        p8 = MEM32(thisp + 8u);
    }
    fprintf(stderr, "[sl#] run this=0x%08x p4=0x%08x p8=0x%08x ret=0x%08x\n",
            (unsigned)thisp, (unsigned)p4, (unsigned)p8, (unsigned)ret);

    if (p4 == 0u) {
        /* The runnable falls back to the literal; print what the fallback actually is. */
        (void)sl_fstring(BS_SL_NONE_LIT, name, sizeof(name));
        fprintf(stderr, "[sl#] name=(null -> \"%s\")\n", name);
    } else if (sl_ok(p4, 12u)) {
        (void)sl_fstring(p4, name, sizeof(name));
        fprintf(stderr, "[sl#] name='%s'\n", name);
    } else {
        fprintf(stderr, "[sl#] name=OOR 0x%08x\n", (unsigned)p4);
    }
    fflush(stderr);
}


/* ---- P50 (task 3) BS_SAVELOAD: who dispatches the load runnable -------------------------
 * FXLoadGameRunnable::Run 0x00f76bde is dispatched from inside x86_sub_00863210 (return
 * 0x0086326f) with its name field null. Naming the dispatching CLASS is the next step: that
 * object is what decided to load, so its vptr identifies the owner of the bad request.
 *
 * WHAT ecx ACTUALLY IS. The lifted body shows the call sequence literally:
 *   cpu->ecx = MEM32(cpu->ebx);  x86_call(cpu, MEM32(cpu->ecx + 8))
 *   cpu->ecx = MEM32(cpu->ebx);  x86_call(cpu, MEM32(cpu->ecx + 0xc))
 *   cpu->ecx = MEM32(cpu->eax);  x86_call(cpu, MEM32(cpu->ecx))
 * so ecx is loaded FROM the object -- it is the VPTR, not the object. The five slots are
 * therefore the class methods at vptr+0, +4, +8 and +0xc, and printing them names the class.
 * (This is worth stating because "ecx is the runnable itself" would have printed a vtable
 * address as if it were an object and every field before it would have been the methods.)
 *
 * Read-only. Every dereference arena-checked: cpu->esp, this, this+4/+8/+0xc, the vptr, and
 * each slot word. Nothing written, no guest function called.
 *
 * Shares BS_SAVELOAD with the [sl#] group so one env var arms both halves of the question:
 * [sl#] shows the request name, [slc#] shows the class that made it. Counts uncapped, 3
 * prints, TOTAL at swap 1200 from the dispatch path.
 */
#define BS_SLC_BOOT 0x00863210u
enum { BS_SLC_PRINT = 3 };

static unsigned long s_slc_count;
static volatile int s_slc_printed = 0;

static void slc_total(void) {
    char buf[96];
    int m = snprintf(buf, sizeof(buf), "[slc#] TOTAL boot=%lu\n",
                     __atomic_load_n(&s_slc_count, __ATOMIC_RELAXED));
    if (m > 0) (void)!write(2, buf, (size_t)m);
}
static void slc_maybe_total(void) {
    if (__atomic_load_n(&s_slc_printed, __ATOMIC_RELAXED)) return;
    if ((unsigned long)g_bs_swap_count < 1200ul) return;
    if (__atomic_exchange_n(&s_slc_printed, 1, __ATOMIC_ACQ_REL)) return;
    slc_total();
}
static void sample_saveload_boot(X86Cpu* cpu, uint32_t target_vma) {
    uint32_t thisp = 0u, ret = 0u, vptr = 0u, f4 = 0u, f8 = 0u, fc = 0u;
    uint32_t s0 = 0u, s4 = 0u, s8 = 0u, sc = 0u, s10 = 0u;
    unsigned long n;

    if (target_vma != BS_SLC_BOOT) return;
    n = __atomic_add_fetch(&s_slc_count, 1ul, __ATOMIC_RELAXED);   /* uncapped */
    slc_maybe_total();
    if (n > (unsigned long)BS_SLC_PRINT) return;

    if (cpu && sl_ok(cpu->esp, 8u)) {
        ret = MEM32(cpu->esp);           /* cdecl: return address at [esp] */
        thisp = MEM32(cpu->esp + 4u);    /* first argument at [esp+4]      */
    }

    if (sl_ok(thisp, 16u)) {
        vptr = MEM32(thisp);
        f4 = MEM32(thisp + 4u);
        f8 = MEM32(thisp + 8u);
        fc = MEM32(thisp + 0xcu);
    }
    fprintf(stderr, "[slc#] this=0x%08x vptr=0x%08x f4=0x%08x f8=0x%08x fc=0x%08x ret=0x%08x\n",
            (unsigned)thisp, (unsigned)vptr, (unsigned)f4, (unsigned)f8, (unsigned)fc,
            (unsigned)ret);

    /* The class methods live at vptr+0, +4, +8, +0xc -- the slots the body actually calls. */
    if (sl_ok(vptr, 20u)) {
        s0 = MEM32(vptr);
        s4 = MEM32(vptr + 4u);
        s8 = MEM32(vptr + 8u);
        sc = MEM32(vptr + 0xcu);
        s10 = MEM32(vptr + 0x10u);
    }
    fprintf(stderr, "[slc#] slots=[0x%08x,0x%08x,0x%08x,0x%08x,0x%08x]\n",
            (unsigned)s0, (unsigned)s4, (unsigned)s8, (unsigned)sc, (unsigned)s10);
    fflush(stderr);
}

/* Deterministic print, OFF the signal path. The SIGALRM summary is kept (see below) but the
 * counters must reach stderr even if the handler never runs -- round 1 armed and printed no
 * TOTAL at all, which left the experiment with no numbers to compare. This fires once, from
 * the ordinary call path, as soon as the swap counter reaches BS_R3_PRINT_SWAP.
 *
 * It lives here rather than in a periodic hook because g_bs_swap_count is directly readable
 * from this function; no P36-style checkpoint machinery is needed. */
#define BS_R3_PRINT_SWAP 1200ul
static volatile int s_r3_printed = 0;
static void r3_maybe_print(void) {
    if (__atomic_load_n(&s_r3_printed, __ATOMIC_RELAXED)) return;
    if ((unsigned long)g_bs_swap_count < BS_R3_PRINT_SWAP) return;
    if (__atomic_exchange_n(&s_r3_printed, 1, __ATOMIC_ACQ_REL)) return;   /* exactly once */
    bs_r3_summary();
}

static void sample_rhi3(X86Cpu* cpu, uint32_t target_vma) {
    (void)cpu;
    /* The print is checked on EVERY dispatch, not only on a wrapper hit: if none of the four
     * is ever a call target (they may be entered by in-function jumps, which bs_diag_on_call
     * cannot see), the counters stay zero AND the line still prints -- an all-zero TOTAL is a
     * real finding, a missing one is not. */
    r3_maybe_print();
    if (target_vma == BS_R3_A3FA6) {
        __atomic_add_fetch(&s_r3_a3fa6, 1ul, __ATOMIC_RELAXED);
    } else if (target_vma == BS_R3_A40BA) {
        __atomic_add_fetch(&s_r3_a40ba, 1ul, __ATOMIC_RELAXED);
    } else if (target_vma == BS_R3_A43D2) {
        __atomic_add_fetch(&s_r3_a43d2, 1ul, __ATOMIC_RELAXED);
    } else if (target_vma == BS_R3_DLIST) {
        __atomic_add_fetch(&s_r3_dlist, 1ul, __ATOMIC_RELAXED);
    } else {
        return;
    }
}
static void sample_movielist(X86Cpu* cpu, uint32_t target_vma) {
    if (target_vma == BS_ML_RENDER) {
        unsigned long n = __atomic_add_fetch(&s_ml_render, 1ul, __ATOMIC_RELAXED);
        ml_ensure_alarm();
        if (n <= (unsigned long)BS_ML_PRT_RENDER) {
            /* cdecl: [esp] is the return address at entry, so the first argument is [esp+4]. */
            const uint32_t self = (cpu && ml_ok(cpu->esp, 8u)) ? MEM32(cpu->esp + 4u) : 0u;
            ml_dump_passes(n, self);
        }
        return;
    }
    if (target_vma == BS_ML_START || target_vma == BS_ML_ADV) {
        const int is_start = (target_vma == BS_ML_START);
        unsigned long n = is_start ? __atomic_add_fetch(&s_ml_start, 1ul, __ATOMIC_RELAXED)
                                   : __atomic_add_fetch(&s_ml_adv, 1ul, __ATOMIC_RELAXED);
        ml_ensure_alarm();
        if (n <= (unsigned long)BS_ML_PRT_MOVIE) {
            const uint32_t self = (cpu && ml_ok(cpu->esp, 8u)) ? MEM32(cpu->esp + 4u) : 0u;
            char buf[128]; char* p = buf;
            p = bs_dlistpop_str(p, is_start ? "[ml#] start n=" : "[ml#] adv n=");
            p = bs_dlistpop_u64(p, n);
            p = bs_dlistpop_str(p, " this=");
            p = bs_dlistpop_hex32(p, self);
            *p++ = '\n';
            (void)!write(2, buf, (size_t)(p - buf));
        }
        return;
    }
    if (target_vma == BS_ML_DLIST) {
        __atomic_add_fetch(&s_ml_dlist, 1ul, __ATOMIC_RELAXED);
        ml_ensure_alarm();
        return;
    }
}
/* Dump the pass records of the engine we were actually handed, once. */
static void ml_dump_passes(unsigned long n, uint32_t self) {
    unsigned int pass;
    char buf[200]; char* p;

    p = buf;
    p = bs_dlistpop_str(p, "[ml#] render n=");
    p = bs_dlistpop_u64(p, n);
    p = bs_dlistpop_str(p, " this=");
    p = bs_dlistpop_hex32(p, self);
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));

    if (!self || !ml_ok(self, 0x134u + (uint32_t)BS_ML_PASSES * 0xcu)) {
        p = buf;
        p = bs_dlistpop_str(p, "[ml#] passes unreadable=1 this=");
        p = bs_dlistpop_hex32(p, self);
        *p++ = '\n';
        (void)!write(2, buf, (size_t)(p - buf));
        return;
    }

    for (pass = 0; pass < (unsigned int)BS_ML_PASSES; ++pass) {
        const uint32_t rec = self + 0x134u + (uint32_t)pass * 0xcu;
        const uint32_t data = MEM32(rec);
        const uint32_t num  = MEM32(rec + 4u);
        const uint32_t max  = MEM32(rec + 8u);
        /* Is this actually a TArray triple, or are we reading something else (the P33
         * mistake: string bytes read as counts)? A real triple has an in-arena data
         * pointer (or null with num==0), num <= max, and a plausible max. */
        int sane;
        if (data == 0u) sane = (num == 0u && max == 0u) ? 1 : 0;
        else sane = (ml_ok(data, 4u) && num <= max && max <= 0x100000u) ? 1 : 0;

        p = buf;
        p = bs_dlistpop_str(p, "[ml#] pass=");
        p = bs_dlistpop_u64(p, (unsigned long long)pass);
        p = bs_dlistpop_str(p, " data=");
        p = bs_dlistpop_hex32(p, data);
        p = bs_dlistpop_str(p, " num=");
        p = bs_dlistpop_u64(p, (unsigned long long)num);
        p = bs_dlistpop_str(p, " max=");
        p = bs_dlistpop_u64(p, (unsigned long long)max);
        p = bs_dlistpop_str(p, sane ? " sane=1" : " sane=0");
        *p++ = '\n';
        (void)!write(2, buf, (size_t)(p - buf));
    }
}
static void sample_seqarr(X86Cpu* cpu, uint32_t target_vma) {
    unsigned long swap;
    uint32_t hi;
    int cp;
    (void)target_vma;
    (void)cpu;

    swap = (unsigned long)g_bs_swap_count;
    if (s_sq.done >= BS_SQ_CPS) return;
    if (swap < k_sq_cp[s_sq.done]) return;
    cp = s_sq.done;
    s_sq.done++;                        /* each checkpoint once, whatever it finds */
    sq_ensure_alarm();

    hi = g_x86_arena.heap_top;
    if ((uint64_t)hi > (uint64_t)g_x86_arena.size) hi = (uint32_t)g_x86_arena.size;
    {
        struct timespec ts0, ts1;
        (void)clock_gettime(CLOCK_MONOTONIC, &ts0);
        if (hi > BS_SQ_LO) {
            const unsigned long n = (unsigned long)(((uint64_t)hi - (uint64_t)BS_SQ_LO) / 4u);
            unsigned long i;
            for (i = 0ul; i < n; ++i) {
                const uint32_t addr = BS_SQ_LO + (uint32_t)(i * 4ul);
                const uint32_t w = MEM32(addr);
                if (w == BS_SQ_EVT) {
                    if (s_sq.evt[cp] < (unsigned long)BS_SQ_KEEP)
                        s_sq.evt_at[cp][s_sq.evt[cp]] = addr;
                    s_sq.evt[cp]++;
                } else if (w == BS_SQ_SEQ) {
                    if (s_sq.seq[cp] < (unsigned long)BS_SQ_KEEP)
                        s_sq.seq_at[cp][s_sq.seq[cp]] = addr;
                    s_sq.seq[cp]++;
                }
            }
        }
        (void)clock_gettime(CLOCK_MONOTONIC, &ts1);
        s_sq.ms[cp] = (unsigned long)(((long long)ts1.tv_sec - (long long)ts0.tv_sec) * 1000ll
                      + ((long long)ts1.tv_nsec - (long long)ts0.tv_nsec) / 1000000ll);
    }

    /* Per-kept-object lines, re-validated first. Events also carry w38: the field the
     * event body iterates. */
    {
        unsigned long j;
        for (j = 0ul; j < s_sq.evt[cp] && j < (unsigned long)BS_SQ_KEEP; ++j) {
            const uint32_t obj = s_sq.evt_at[cp][j];
            uint32_t w0 = 0u, w38 = 0u;
            char lb[160]; char* q = lb;
            if (sq_ok(obj, 0x3cu)) { w0 = MEM32(obj); w38 = MEM32(obj + 0x38u); }
            q = bs_dlistpop_str(q, "[sq#] swap=");
            q = bs_dlistpop_u64(q, swap);
            q = bs_dlistpop_str(q, " cls=evt obj=");
            q = bs_dlistpop_hex32(q, obj);
            q = bs_dlistpop_str(q, " w0=");
            q = bs_dlistpop_hex32(q, w0);
            q = bs_dlistpop_str(q, " w38=");
            q = bs_dlistpop_hex32(q, w38);
            *q++ = '\n';
            (void)!write(2, lb, (size_t)(q - lb));
        }
        for (j = 0ul; j < s_sq.seq[cp] && j < (unsigned long)BS_SQ_KEEP; ++j) {
            const uint32_t obj = s_sq.seq_at[cp][j];
            uint32_t w0 = 0u;
            char lb[128]; char* q = lb;
            if (sq_ok(obj, 4u)) w0 = MEM32(obj);
            q = bs_dlistpop_str(q, "[sq#] swap=");
            q = bs_dlistpop_u64(q, swap);
            q = bs_dlistpop_str(q, " cls=seq obj=");
            q = bs_dlistpop_hex32(q, obj);
            q = bs_dlistpop_str(q, " w0=");
            q = bs_dlistpop_hex32(q, w0);
            *q++ = '\n';
            (void)!write(2, lb, (size_t)(q - lb));
        }
    }
}
static void sample_pgate(X86Cpu* cpu, uint32_t target_vma) {
    if (target_vma == BS_PG_INIT) {
        unsigned long n = __atomic_add_fetch(&s_pg_init, 1ul, __ATOMIC_RELAXED);
        pg_ensure_alarm();
        if (n <= (unsigned long)BS_PG_PRT_INIT) {
            /* Player-gate object. 0xFF when null so 'no object' is visibly distinct from 0. */
            uint32_t obj = pg_ok(BS_PG_GATE, 4u) ? MEM32(BS_PG_GATE) : 0u;
            uint32_t gate = 0xFFu;
            /* THE MOMENT MATTERS: this is UGameEngine::Init's ENTRY. The local player does not
             * exist yet -- UGameViewportClient::eventInit (0x008c7cb0) creates it later in Init
             * -- so gpn=0 here is EXPECTED and says nothing about whether a player exists.
             * The column is named gpn_at_entry for that reason. The live value is [gp#]'s,
             * which samples the same field across the run. Reading gpn=0 here as 'the player
             * is absent' was the P34 misreading this label exists to prevent.
             * bs_gengine(): the OBJECT, one dereference past the slot; signed because the
             * gate compares with jle. Engine null-checked before the +0x1b4 read. */
            uint32_t engine = bs_gengine();
            long gpn = -1;
            char buf[160]; char* p = buf;

            if (obj && pg_ok(obj, 0x115u)) gate = (uint32_t)MEM8(obj + 0x114u);
            if (engine && pg_ok(engine, 0x1b8u)) gpn = (long)(int32_t)MEM32(engine + 0x1b4u);

            p = bs_dlistpop_str(p, "[pg#] init n=");
            p = bs_dlistpop_u64(p, n);
            p = bs_dlistpop_str(p, " obj=");
            p = bs_dlistpop_hex32(p, obj);
            p = bs_dlistpop_str(p, " gate=");
            p = bs_dlistpop_hex32(p, gate);
            p = bs_dlistpop_str(p, " gpn_at_entry=");
            /* Printed as the SIGNED value the gate actually compares (jle). A negative reading
             * is meaningful, so it is shown, not folded to 0; -1 also marks "engine unreadable". */
            if (gpn < 0) {
                *p++ = '-';
                p = bs_dlistpop_u64(p, (unsigned long long)(-gpn));
            } else {
                p = bs_dlistpop_u64(p, (unsigned long long)gpn);
            }
            *p++ = '\n';
            (void)!write(2, buf, (size_t)(p - buf));
        }
        return;
    }
    if (target_vma == BS_PG_SEQT) {
        __atomic_add_fetch(&s_pg_seqt, 1ul, __ATOMIC_RELAXED);
        pg_ensure_alarm();
        return;
    }
    if (target_vma == BS_PG_SEQE) {
        __atomic_add_fetch(&s_pg_seqe, 1ul, __ATOMIC_RELAXED);
        pg_ensure_alarm();
        return;
    }
    if (target_vma == BS_PG_THROW) {
        unsigned long n = __atomic_add_fetch(&s_pg_throw, 1ul, __ATOMIC_RELAXED);
        pg_ensure_alarm();
        if (n <= (unsigned long)BS_PG_PRT_THROW) {
            /* [esp] is the guest return address at the stub's entry: read it before
             * anything touches the stack. */
            uint32_t ret = (cpu && pg_ok(cpu->esp, 4u)) ? MEM32(cpu->esp) : 0u;
            char buf[128]; char* p = buf;
            p = bs_dlistpop_str(p, "[pg#] throw n=");
            p = bs_dlistpop_u64(p, n);
            p = bs_dlistpop_str(p, " ret=");
            p = bs_dlistpop_hex32(p, ret);
            p = bs_dlistpop_str(p, " tick=");
            p = bs_dlistpop_u64(p, (unsigned long long)g_bs_swap_count);
            *p++ = '\n';
            (void)!write(2, buf, (size_t)(p - buf));
        }
        return;
    }
}
/* Bounded engine read: returns 0 unless the whole [p, p+n) window is inside the arena. */
static int fg_ok(uint32_t p, uint32_t n) {
    return p >= 0x1000u && (uint64_t)p + (uint64_t)n <= (uint64_t)g_x86_arena.size;
}

/* Dump the engine's per-pass movie counts, and the first movie's +0x38 byte when the array
 * is populated. Called only for the first BS_FG_PRT_RENDER Render entries. */
static void fg_dump_passes(unsigned long n) {
    uint32_t engine = fg_ok(BS_FG_ENGINE, 4u) ? MEM32(BS_FG_ENGINE) : 0u;
    unsigned int pass;
    char buf[256]; char* p = buf;

    if (!engine || !fg_ok(engine, 0x134u + (uint32_t)BS_FG_PASSES * 0xcu)) {
        p = bs_dlistpop_str(p, "[fg#] render n=");
        p = bs_dlistpop_u64(p, n);
        p = bs_dlistpop_str(p, " engine=");
        p = bs_dlistpop_hex32(p, engine);
        p = bs_dlistpop_str(p, " unreadable=1\n");
        (void)!write(2, buf, (size_t)(p - buf));
        return;
    }

    for (pass = 0; pass < (unsigned int)BS_FG_PASSES; ++pass) {
        const uint32_t rec = engine + 0x134u + (uint32_t)pass * 0xcu;
        const uint32_t data = MEM32(rec);          /* +0x134 offset: the array */
        const uint32_t num  = MEM32(rec + 4u);     /* +0x138 offset: the count */
        p = buf;
        p = bs_dlistpop_str(p, "[fg#] render n=");
        p = bs_dlistpop_u64(p, n);
        p = bs_dlistpop_str(p, " pass=");
        p = bs_dlistpop_u64(p, (unsigned long long)pass);
        p = bs_dlistpop_str(p, " num=");
        p = bs_dlistpop_u64(p, (unsigned long long)num);
        p = bs_dlistpop_str(p, " data=");
        p = bs_dlistpop_hex32(p, data);
        (void)!write(2, buf, (size_t)(p - buf));

        /* Only a non-null array can name a first movie; its +0x38 byte is the only movie
         * field read, and only when that byte is inside the arena. */
        if (data && num && fg_ok(data, 4u)) {
            const uint32_t movie = MEM32(data);
            p = buf;
            if (movie && fg_ok(movie, 0x39u)) {
                p = bs_dlistpop_str(p, " movie=");
                p = bs_dlistpop_hex32(p, movie);
                p = bs_dlistpop_str(p, " b38=");
                p = bs_dlistpop_u64(p, (unsigned long long)MEM8(movie + 0x38u));
            } else {
                p = bs_dlistpop_str(p, " movie=");
                p = bs_dlistpop_hex32(p, movie);
                p = bs_dlistpop_str(p, " b38=none");
            }
            *p++ = '\n';
            (void)!write(2, buf, (size_t)(p - buf));
        } else {
            (void)!write(2, "\n", 1u);   /* no array/movie line to add: just end the pass line */
        }
    }
}

static void sample_fxgate(X86Cpu* cpu, uint32_t target_vma) {
    (void)cpu;
    if (target_vma == BS_FG_VP) {
        unsigned long n = __atomic_add_fetch(&s_fg_vp, 1ul, __ATOMIC_RELAXED);
        fg_ensure_alarm();
        if (n <= (unsigned long)BS_FG_PRT_VP) {
            char buf[128]; char* p = buf;
            p = bs_dlistpop_str(p, "[fg#] vp n=");
            p = bs_dlistpop_u64(p, n);
            p = bs_dlistpop_str(p, " tick=");
            p = bs_dlistpop_u64(p, (unsigned long long)g_bs_swap_count);
            p = bs_dlistpop_str(p, " togglegfx=");
            p = bs_dlistpop_u64(p, (unsigned long long)(fg_ok(BS_FG_TGFX, 1u) ? MEM8(BS_FG_TGFX) : 0u));
            p = bs_dlistpop_str(p, " toggleui=");
            p = bs_dlistpop_u64(p, (unsigned long long)(fg_ok(BS_FG_TUI, 1u) ? MEM8(BS_FG_TUI) : 0u));
            *p++ = '\n';
            (void)!write(2, buf, (size_t)(p - buf));
        }
        return;
    }
    if (target_vma == BS_FG_RENDER) {
        unsigned long n = __atomic_add_fetch(&s_fg_render, 1ul, __ATOMIC_RELAXED);
        fg_ensure_alarm();
        if (n <= (unsigned long)BS_FG_PRT_RENDER) fg_dump_passes(n);
        return;
    }
    if (target_vma == BS_FG_DLIST) {
        unsigned long n = __atomic_add_fetch(&s_fg_dlist, 1ul, __ATOMIC_RELAXED);
        fg_ensure_alarm();
        if (n <= (unsigned long)BS_FG_PRT_DEEP) {
            char buf[96]; char* p = buf;
            p = bs_dlistpop_str(p, "[fg#] dlist n=");
            p = bs_dlistpop_u64(p, n);
            p = bs_dlistpop_str(p, "\n");
            (void)!write(2, buf, (size_t)(p - buf));
        }
        return;
    }
    if (target_vma == BS_FG_D65) {
        unsigned long n = __atomic_add_fetch(&s_fg_d65, 1ul, __ATOMIC_RELAXED);
        fg_ensure_alarm();
        if (n <= (unsigned long)BS_FG_PRT_DEEP) {
            char buf[96]; char* p = buf;
            p = bs_dlistpop_str(p, "[fg#] d65 n=");
            p = bs_dlistpop_u64(p, n);
            p = bs_dlistpop_str(p, "\n");
            (void)!write(2, buf, (size_t)(p - buf));
        }
        return;
    }
}

/* P18b BS_VPVT=1: one bounded guest-heap scan for live vptr stores to the
 * GameViewportClient loading-screen vtable 0x01b31ac0 or a nearby derived
 * vtable in [0x01b31000,0x01b32000). Fires once at the first tick >= 600.
 * guest_heap_lo is 0x04000000 (bs_arena_init's initial heap_top); heap_top is
 * read live. At most 16 M dwords (64 MB) are read in 4-byte steps: a 64 MB
 * window centred on the captured live viewport object, or starting at
 * guest_heap_lo if no viewport was captured, clipped to [lo,heap_top). */
enum { BS_VPVT_MIN_TICK = 600, BS_VPVT_MAX_HITS = 8,
       BS_VPVT_MAX_DWORDS = 16u * 1024u * 1024u };
static volatile uint32_t s_vpvt_object = 0u;
static volatile int s_vpvt_fired = 0;

static void sample_vpvt(X86Cpu* cpu, uint32_t target_vma) {
    const uint32_t heap_lo = 0x04000000u;
    uint32_t heap_top = g_x86_arena.heap_top;
    uint32_t anchor, lo, hi, n, i, nhits = 0u;
    uint32_t hits[BS_VPVT_MAX_HITS];
    uint32_t vals[BS_VPVT_MAX_HITS];
    uint64_t raw_lo, raw_hi;
    const unsigned long tick = (unsigned long)g_bs_tick_count;

    /* The viewport tick passes its object as the first stack argument; capture
     * it so the bounded window covers the live object. */
    if (target_vma == 0x0137fa98u || target_vma == 0x00f87004u) {
        const uint32_t obj = ((uint64_t)cpu->esp + 4u <= (uint64_t)g_x86_arena.size)
                           ? MEM32(cpu->esp + 4u) : 0u;
        if (obj >= heap_lo && (uint64_t)obj + 4u <= heap_top)
            __atomic_store_n(&s_vpvt_object, obj, __ATOMIC_RELAXED);
    }
    if (tick < (unsigned long)BS_VPVT_MIN_TICK) return;
    if (__atomic_exchange_n(&s_vpvt_fired, 1, __ATOMIC_ACQ_REL)) return;

    if ((uint64_t)heap_top > (uint64_t)g_x86_arena.size)
        heap_top = (uint32_t)g_x86_arena.size;
    anchor = __atomic_load_n(&s_vpvt_object, __ATOMIC_RELAXED);
    if (anchor < heap_lo || anchor > heap_top) anchor = heap_lo;
    raw_lo = anchor > 0x02000000u ? (uint64_t)anchor - 0x02000000u : (uint64_t)heap_lo;
    if (raw_lo < heap_lo) raw_lo = heap_lo;
    lo = (uint32_t)raw_lo;
    raw_hi = (uint64_t)lo + (uint64_t)BS_VPVT_MAX_DWORDS * 4u;
    if (raw_hi > heap_top) raw_hi = heap_top;
    hi = (uint32_t)raw_hi;
    n = hi > lo ? (hi - lo) / 4u : 0u;

    for (i = 0u; i < n; ++i) {
        const uint32_t addr = lo + i * 4u;
        const uint32_t val = MEM32(addr);
        if ((val == 0x01b31ac0u || (val >= 0x01b31000u && val < 0x01b32000u)) &&
            nhits < BS_VPVT_MAX_HITS) {
            hits[nhits] = addr; vals[nhits] = val; ++nhits;
        }
    }
    fprintf(stderr,
            "[bs-vpvt] SCAN tick=%lu lo=0x%08x hi=0x%08x dwords=%lu "
            "heap_top=0x%08x anchor=0x%08x hits=%u\n",
            tick, lo, hi, (unsigned long)n, heap_top, anchor, nhits);
    for (i = 0u; i < nhits; ++i) {
        const uint32_t obj = hits[i], vt = vals[i];
        fprintf(stderr, "[bs-vpvt] hit=0x%08x val=0x%08x tick=%lu\n", obj, vt, tick);
        if ((uint64_t)obj + 64u > (uint64_t)g_x86_arena.size ||
            (uint64_t)vt + 52u > (uint64_t)g_x86_arena.size) {
            fprintf(stderr, "[bs-vpvt] obj=0x%08x vt=0x%08x out-of-arena\n", obj, vt);
            continue;
        }
        fprintf(stderr, "[bs-vpvt] obj=0x%08x vt=0x%08x d0..d15=", obj, vt);
        for (unsigned j = 0u; j < 16u; ++j)
            fprintf(stderr, "%s0x%08x", j ? "," : "", MEM32(obj + j * 4u));
        fprintf(stderr, " slots=");
        for (unsigned j = 0u; j < 13u; ++j)
            fprintf(stderr, "%s0x%08x", j ? "," : "", MEM32(vt + j * 4u));
        fprintf(stderr, " tick=%lu\n", tick);
    }
    fflush(NULL);
}

/* P19 BS_MENUOBJ=1: capture UXMainMenu ctor entry 0x0102023a this=[esp+4]
 * (x86 member function, return address on top), up to 4 distinct arena-valid
 * objects; one first-sighting line per object. Dump the first 24 dwords at the
 * first tick >=300 and the first tick >=600; count Advance 0x005d6a2e and the
 * empty +0xe8 stub 0x005da896. SIGALRM emits FINAL totals before chaining. */
enum { BS_MENUOBJ_MAX = 4 };
static volatile uint32_t s_menuobj_this[BS_MENUOBJ_MAX];
static volatile unsigned long long s_menuobj_adv = 0ull, s_menuobj_e8 = 0ull;
static volatile int s_menuobj_alarm_installed = 0, s_menuobj_done[2];
static struct sigaction s_menuobj_prev_alarm;
static uint32_t menuobj_rd(uint32_t p) {
    return p >= 0x1000u && (uint64_t)p + 4u <= (uint64_t)g_x86_arena.size ? MEM32(p) : 0u;
}
static void menuobj_dump(unsigned long tick) {
    for (int i = 0; i < BS_MENUOBJ_MAX; ++i) {
        const uint32_t o = __atomic_load_n(&s_menuobj_this[i], __ATOMIC_RELAXED);
        uint32_t d[24];
        if (!o) continue;
        for (int j = 0; j < 24; ++j) d[j] = menuobj_rd(o + 4u * (unsigned)j);
        fprintf(stderr, "[bs-menu] tick=%lu obj=0x%08x d00=0x%08x d04=0x%08x d08=0x%08x d0c=0x%08x d10=0x%08x d14=0x%08x d18=0x%08x d1c=0x%08x d20=0x%08x d24=0x%08x d28=0x%08x d2c=0x%08x d30=0x%08x d34=0x%08x d38=0x%08x d3c=0x%08x d40=0x%08x d44=0x%08x d48=0x%08x d4c=0x%08x d50=0x%08x d54=0x%08x d58=0x%08x d5c=0x%08x\n",
                tick, o, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], d[8], d[9], d[10], d[11], d[12], d[13], d[14], d[15], d[16], d[17], d[18], d[19], d[20], d[21], d[22], d[23]);
        fflush(stderr);
    }
}
static void bs_menuobj_alarm(int sig, siginfo_t* info, void* ctx) {
    char buf[192]; char* p = buf;
    p = bs_dlistpop_str(p, "[bs-menu] FINAL advance=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_menuobj_adv, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " stub_e8=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_menuobj_e8, __ATOMIC_RELAXED));
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
    if (s_menuobj_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_menuobj_prev_alarm.sa_sigaction) { s_menuobj_prev_alarm.sa_sigaction(sig, info, ctx); return; }
    } else if (s_menuobj_prev_alarm.sa_handler == SIG_IGN) return;
    _exit(128 + sig);
}
static void sample_menuobj(X86Cpu* cpu, uint32_t target_vma) {
    if (target_vma == 0x005d6a2eu) __atomic_fetch_add(&s_menuobj_adv, 1ull, __ATOMIC_RELAXED);
    else if (target_vma == 0x005da896u) __atomic_fetch_add(&s_menuobj_e8, 1ull, __ATOMIC_RELAXED);
    else if (target_vma == 0x0102023au) {
        const uint32_t o = menuobj_rd(cpu->esp + 4u);
        for (int i = 0; o && i < BS_MENUOBJ_MAX; ++i) {
            uint32_t seen = 0;
            if (__atomic_compare_exchange_n(&s_menuobj_this[i], &seen, o, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                fprintf(stderr, "[bs-menu] ctor this=0x%08x vt=0x%08x tick=%lu\n",
                        o, menuobj_rd(o), (unsigned long)g_bs_tick_count);
                fflush(stderr);
                break;
            }
            if (seen == o) break;
        }
    }
    if (!__atomic_exchange_n(&s_menuobj_alarm_installed, 1, __ATOMIC_ACQ_REL)) {
        struct sigaction sa; memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = bs_menuobj_alarm;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGALRM, &sa, &s_menuobj_prev_alarm);
    }
    const unsigned long tick = (unsigned long)g_bs_tick_count;
    for (int stage = 0; stage < 2; ++stage)
        if (tick >= (stage ? 600ul : 300ul) &&
            !__atomic_exchange_n(&s_menuobj_done[stage], 1, __ATOMIC_ACQ_REL)) menuobj_dump(tick);
}

/* P19-e8: the engine's per-frame UI loop dispatches the empty stub 0x005da896
 * through vtable slot +0xe8 while the real Advance 0x005d6a2e sits at +0xe4 and
 * is bypassed. Once after tick 5, patch the two movie-player vtable slots in the
 * guest arena (only if they still hold the stub), then count dispatches to each
 * target for the whole run. Env-gated, no other probe group emits. */
static void sample_patch_e8(X86Cpu* cpu, uint32_t target_vma) {
    (void)cpu;
    const uint32_t stub_vma = 0x005da896u;
    const uint32_t advance_vma = 0x005d6a2eu;

    if (!__atomic_load_n(&s_bs_e8_patched, __ATOMIC_RELAXED) &&
        g_bs_tick_count > 5ull &&
        !__atomic_exchange_n(&s_bs_e8_patched, 1, __ATOMIC_ACQ_REL)) {
        const uint32_t slot_addr[2] = {0x01b00c80u, 0x01a69e50u};
        for (int i = 0; i < 2; ++i) {
            const uint32_t addr = slot_addr[i];
            const uint32_t old = MEM32(addr);
            if (old == stub_vma) {
                MEM32(addr) = advance_vma;
                fprintf(stderr, "[bs-e8] patch addr=0x%08x old=0x%08x new=0x%08x tick=%lu\n",
                        addr, old, advance_vma, (unsigned long)g_bs_tick_count);
            } else {
                fprintf(stderr, "[bs-e8] skip addr=0x%08x old=0x%08x tick=%lu\n",
                        addr, old, (unsigned long)g_bs_tick_count);
            }
            fflush(NULL);
        }
    }

    if (target_vma == advance_vma) {
        __atomic_fetch_add(&s_bs_e8_advance, 1ull, __ATOMIC_RELAXED);
    } else if (target_vma == stub_vma) {
        __atomic_fetch_add(&s_bs_e8_stub, 1ull, __ATOMIC_RELAXED);
    } else {
        return;
    }
    const unsigned long long n =
        __atomic_fetch_add(&s_bs_e8_total, 1ull, __ATOMIC_RELAXED) + 1ull;
    if ((n % 500ull) == 0ull) {
        fprintf(stderr, "[bs-e8] advance=%lu stub=%lu tick=%lu\n",
                (unsigned long)__atomic_load_n(&s_bs_e8_advance, __ATOMIC_RELAXED),
                (unsigned long)__atomic_load_n(&s_bs_e8_stub, __ATOMIC_RELAXED),
                (unsigned long)g_bs_tick_count);
        fflush(NULL);
    }
}


/* ---- R33 BS_MENUPROBE: live movie objects + per-vtable +0xe8 dispatch -------
 * One knob (BS_MENUPROBE=<tick>, default 300) does both:
 *   - candidate movie objects come from FGFxEngine::Tick's two live movie arrays
 *     (engine+0x124/+0x128 and +0x178/+0x17c), the movie init/registration and
 *     UXMainMenu ctor entries, and the objects seen at the +0xe8 stub/Advance;
 *     only objects whose vptr lies in __const/__data are kept;
 *   - at the chosen tick each object reports vptr, its +0xe8 slot, wrapper
 *     +0x30 (movie def) / +0x34 (movie root), root+0xc4 (display-list count)
 *     and root+0xd8 (current frame). The menu def is the live pointer
 *     captured by Task 2's LoadSwfMovie return hook; its root's first
 *     display entries are decoded with the P18 stride 0x7c layout;
 *   - every dispatch to 0x005da896 / 0x005d6a2e is counted per calling vtable.
 * SIGALRM emits the per-vtable table before chaining to the runner handler. */
enum { BS_MP_MAX_OBJS = 96, BS_MP_MAX_VT = 48, BS_MP_ENTRIES = 8 };
static volatile uint32_t s_mp_obj[BS_MP_MAX_OBJS];
static volatile uint32_t s_mp_engine = 0u;   /* last FGFxEngine::Tick a0, for Task 4F */
static volatile uint32_t s_mp_vt[BS_MP_MAX_VT], s_mp_vt_target[BS_MP_MAX_VT];
static volatile unsigned long long s_mp_vt_n[BS_MP_MAX_VT];
static volatile unsigned long long s_mp_calls = 0ull, s_mp_stub = 0ull, s_mp_adv = 0ull;
static volatile int s_mp_alarm_installed = 0, s_mp_dumped = 0, s_mp_first = 0;
static struct sigaction s_mp_prev_alarm;
static const uint32_t k_mp_stub = 0x005da896u, k_mp_advance = 0x005d6a2eu;

/* ---- Task 4W: native screen-flow presence + SwfMovie residency -------------
 * Rides BS_MENUPROBE=<tick>; no env var of its own. These six addresses are
 * REAL function bodies in nm -arch i386. The matching entries in
 * analysis/internal_stubs.txt (0x01a43df4 -> 0x01190322, etc.) are pointer
 * CELLS read by movl, not call targets, so they are deliberately not hooked:
 * hooking them would be a thunk-only probe. eid is a process-wide monotonic
 * event id across all [sf#] hits; caller is the guest return address.
 * First 4 hits per address print live; SIGALRM emits the complete table,
 * including zero-hit addresses, so unreachable hooks cannot look like zeros. */
enum { BS_SF_SLOTS = 6 };
static const uint32_t k_sf_addr[BS_SF_SLOTS] = {
    0x01190322u, 0x01194d2au, 0x01194d46u,
    0x01194d82u, 0x011958d2u, 0x011d5e36u
};
static const char* const k_sf_name[BS_SF_SLOTS] = {
    "UXScreenFlow::InternalConstructor",
    "UXScreenFlow_PlayMovie::InternalConstructor",
    "UXScreenFlowNode::InternalConstructor",
    "UXScreenFlowNode_PlayScreenFlow::InternalConstructor",
    "UXScreenFlowNode::OnActivate",
    "UXSeqAct_PlayScreenFlow::InternalConstructor"
};
static volatile unsigned long long s_sf_n[BS_SF_SLOTS];
static volatile unsigned long long s_sf_first_tick[BS_SF_SLOTS];
static volatile unsigned long long s_sf_first_eid[BS_SF_SLOTS];
static volatile uint32_t s_sf_first_caller[BS_SF_SLOTS];
static volatile unsigned long long s_sf_event = 0ull;
static volatile unsigned long long s_sf_ctor_seen = 0ull, s_sf_start_after_ctor = 0ull;
static volatile int s_mp_dumped_late = 0;
static const uint32_t k_swf_vptr = 0x01a6a288u;   /* __ZTV9USwfMovie + 8 */

static int mp_ok(uint32_t p, uint64_t need) {
    return p >= 0x10000u && (uint64_t)p + need <= (uint64_t)g_x86_arena.size;
}
/* __TEXT __const, __DATA __data and __DATA __const (Mach-O load commands). */
static int mp_vt_ok(uint32_t v) {
    return (v >= 0x016597c0u && v < 0x0170f2b0u) ||
           (v >= 0x01a569a0u && v < 0x01ae0c50u) ||
           (v >= 0x01ae24e0u && v < 0x01bce4c4u);
}

/* ---- Task 4n: raw words + printable strings; no layout reconstruction ------
 * A word is flagged only when it is an arena address whose first 12 bytes
 * decode as a printable char-pointer/FName (the existing mv_decode_swf_name handles
 * both narrow and UE wide names). Nothing is inferred about object layout. */
static void mn_add(volatile uint32_t* list, uint32_t o) {
    if (!mp_ok(o, 4u)) return;
    for (int i = 0; i < BS_MN_MAX; ++i) {
        uint32_t seen = __atomic_load_n(&list[i], __ATOMIC_RELAXED);
        if (seen == o) return;
        if (seen == 0u && __atomic_compare_exchange_n(&list[i], &seen, o, 0,
                __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    }
}
static int mn_ascii_at(uint32_t vma, char* out, size_t cap) {
    char d[16];
    if (!mp_ok(vma, 12u)) return 0;
    mv_decode_swf_name(vma, d, sizeof(d));
    if (!((d[0] >= 'A' && d[0] <= 'Z') || (d[0] >= 'a' && d[0] <= 'z') ||
          d[0] == '_')) return 0;
    if (d[1] == '\0') return 0;
    for (size_t k = 1u; d[k]; ++k) {
        const char c = d[k];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '.' ||
              c == ':' || c == '/' || c == '-')) return 0;
    }
    snprintf(out, cap, "%s", d);
    return 1;
}
static void mn_emit_ctor_line(unsigned long tick) {
    int expected = 0;
    if (!__atomic_compare_exchange_n(&s_mn_ctor_logged, &expected, 1, 0,
            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    char buf[192]; char* p = buf;
    p = bs_dlistpop_str(p, "[mnobj] UXMainMenu::InternalConstructor 0x0102023a hits=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_mn_ctor_n, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " first_tick=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_mn_ctor_tick, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " dump_tick=");
    p = bs_dlistpop_u64(p, (unsigned long long)tick);
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
}
static void mn_dump_words(const char* tag, int idx, uint32_t obj, unsigned long tick) {
    for (unsigned off = 0u; off < 0x60u; off += 4u) {
        const uint32_t w = mp_ok(obj + off, 4u) ? MEM32(obj + off) : 0u;
        char ascii[32], extra[80], tail[32];
        extra[0] = '\0';
        if (mn_ascii_at(w, ascii, sizeof(ascii)))
            snprintf(extra, sizeof(extra), " str='%s'", ascii);
        /* Only label an exact pointer match to a constructor-captured player. */
        for (int k = 0; k < BS_MN_MAX; ++k) {
            const uint32_t plr = __atomic_load_n(&s_mn_plr_obj[k], __ATOMIC_RELAXED);
            if (plr && w == plr) {
                snprintf(tail, sizeof(tail), " player#%d", k);
                strncat(extra, tail, sizeof(extra) - strlen(extra) - 1u);
                break;
            }
        }
        fprintf(stderr, "[mnobj] tick=%lu %s#%d +off=0x%02x w=0x%08x%s\n",
                tick, tag, idx, off, w, extra);
    }
    fflush(stderr);
}
static void mn_view_dump(unsigned long tick) {
    mn_emit_ctor_line(tick);
    uint32_t menu[BS_MN_MAX * 2]; int nm = 0;
    for (int i = 0; i < BS_MP_MAX_OBJS && nm < (int)(BS_MN_MAX * 2); ++i) {
        const uint32_t o = __atomic_load_n(&s_mp_obj[i], __ATOMIC_RELAXED);
        if (o && mp_ok(o, 4u) && MEM32(o) == 0x01b6ae28u) menu[nm++] = o;
    }
    for (int i = 0; i < BS_MN_MAX && nm < (int)(BS_MN_MAX * 2); ++i) {
        const uint32_t o = __atomic_load_n(&s_mn_menu_obj[i], __ATOMIC_RELAXED);
        if (!o) continue;
        int seen = 0;
        for (int j = 0; j < nm; ++j) if (menu[j] == o) { seen = 1; break; }
        if (!seen) menu[nm++] = o;
    }
    fprintf(stderr, "[mnobj] tick=%lu MENU_OBJECTS=%d live_menu_def=0x%08x\n",
            tick, nm, __atomic_load_n(&s_mv_live_menu_def, __ATOMIC_RELAXED));
    fflush(stderr);
    for (int i = 0; i < nm; ++i) {
        const uint32_t o = menu[i];
        fprintf(stderr, "[mnobj] tick=%lu menu#%d obj=0x%08x vt=0x%08x\n",
                tick, i, o, mp_ok(o, 4u) ? MEM32(o) : 0u);
        mn_dump_words("menu", i, o, tick);
    }
    int np = 0;
    for (int i = 0; i < BS_MN_MAX; ++i) {
        const uint32_t o = __atomic_load_n(&s_mn_plr_obj[i], __ATOMIC_RELAXED);
        if (!o) continue;
        const uint32_t def = mp_ok(o + 0x34u, 4u) ? MEM32(o + 0x30u) : 0u;
        const uint32_t root = mp_ok(o + 0x34u, 4u) ? MEM32(o + 0x34u) : 0u;
        const uint32_t live = __atomic_load_n(&s_mv_live_menu_def, __ATOMIC_RELAXED);
        fprintf(stderr,
                "[mnobj] tick=%lu player#%d obj=0x%08x vt=0x%08x def30=0x%08x "
                "root34=0x%08x zero_def=%d zero_root=%d is_menu_def=%d "
                "live_menu_def=0x%08x\n",
                tick, i, o, mp_ok(o, 4u) ? MEM32(o) : 0u, def, root,
                def ? 0 : 1, root ? 0 : 1, (def && live && def == live) ? 1 : 0, live);
        mn_dump_words("player", i, o, tick);
        ++np;
    }
    fprintf(stderr, "[mnobj] tick=%lu PLAYER_OBJECTS=%d\n", tick, np);
    fflush(stderr);
}
static const char* mp_class(uint32_t vt, uint32_t disp) {
    if (vt == 0x01b07548u || disp == 0x0074ca8cu) return "GFxSpriteContainer";
    if (vt == 0x01b08238u || disp == 0x00768b98u) return "GFxEditTextCharacter";
    if (vt == 0x01b063c0u || disp == 0x006ed29cu) return "GFxGenericCharacter";
    if (vt == 0x01b06070u || disp == 0x006ecf06u) return "GFxCharacterBase/noop";
    if (vt == 0x01b06160u) return "GFxCharacterDerived";
    return "unknown";
}
static void mp_add_obj(uint32_t o) {
    /* Keep raw candidates; the vptr is often still 0 at constructor entry.
     * The tick dump applies the __const/__data vptr + non-empty slot filter. */
    if (!mp_ok(o, 0xe0u) || (o & 3u)) return;
    for (int i = 0; i < BS_MP_MAX_OBJS; ++i) {
        uint32_t seen = __atomic_load_n(&s_mp_obj[i], __ATOMIC_RELAXED);
        if (seen == o) return;
        if (seen == 0u && __atomic_compare_exchange_n(&s_mp_obj[i], &seen, o, 0,
                __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    }
}
static void mp_engine_arrays(X86Cpu* cpu) {
    const uint32_t engine = MEM32(cpu->esp + 4u);
    if (!mp_ok(engine, 0x180u)) return;
    __atomic_store_n(&s_mp_engine, engine, __ATOMIC_RELAXED);
    for (int loop = 0; loop < 2; ++loop) {
        uint32_t n = MEM32(engine + (loop ? 0x17cu : 0x128u));
        uint32_t arr = MEM32(engine + (loop ? 0x178u : 0x124u));
        if (n > 32u) n = 32u;
        if (!n || !mp_ok(arr, (uint64_t)n * 4u)) continue;
        for (uint32_t i = 0u; i < n; ++i) mp_add_obj(MEM32(arr + 4u * i));
    }
}
static void mp_dispatch(X86Cpu* cpu, uint32_t target) {
    const uint32_t o = MEM32(cpu->esp + 4u);
    const uint32_t vt = mp_ok(o, 4u) ? MEM32(o) : 0u;
    const uint32_t slot = mp_vt_ok(vt) ? MEM32(vt + 0xe8u) : 0u;
    mp_add_obj(o);
    __atomic_fetch_add(&s_mp_calls, 1ull, __ATOMIC_RELAXED);
    if (target == k_mp_stub) __atomic_fetch_add(&s_mp_stub, 1ull, __ATOMIC_RELAXED);
    else __atomic_fetch_add(&s_mp_adv, 1ull, __ATOMIC_RELAXED);
    for (int i = 0; i < BS_MP_MAX_VT; ++i) {
        uint32_t seen = __atomic_load_n(&s_mp_vt[i], __ATOMIC_RELAXED);
        if (seen == vt && __atomic_load_n(&s_mp_vt_target[i], __ATOMIC_RELAXED) == target) {
            __atomic_fetch_add(&s_mp_vt_n[i], 1ull, __ATOMIC_RELAXED);
            return;
        }
        if (seen == 0u && __atomic_compare_exchange_n(&s_mp_vt[i], &seen, vt, 0,
                __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            __atomic_store_n(&s_mp_vt_target[i], target, __ATOMIC_RELAXED);
            __atomic_fetch_add(&s_mp_vt_n[i], 1ull, __ATOMIC_RELAXED);
            if (__atomic_fetch_add(&s_mp_first, 1, __ATOMIC_RELAXED) < 12)
                fprintf(stderr, "[bs-menuprobe] E8 first obj=0x%08x vt=0x%08x slot=0x%08x target=0x%08x tick=%lu\n",
                        o, vt, slot, target, (unsigned long)g_bs_tick_count);
            return;
        }
    }
}
static void mp_dump(unsigned long tick) {
    int reported = 0, candidates = 0;
    for (int i = 0; i < BS_MP_MAX_OBJS; ++i)
        if (__atomic_load_n(&s_mp_obj[i], __ATOMIC_RELAXED)) ++candidates;
    fprintf(stderr, "[bs-menuprobe] OBJDUMP tick=%lu candidates=%d\n", tick, candidates);
    mn_view_dump(tick);   /* Task 4n: raw words + printable strings, same knob */
    for (int i = 0; i < BS_MP_MAX_OBJS; ++i) {
        const uint32_t o = __atomic_load_n(&s_mp_obj[i], __ATOMIC_RELAXED);
        if (!o) continue;
        const uint32_t vt = MEM32(o), slot = mp_vt_ok(vt) ? MEM32(vt + 0xe8u) : 0u;
        if (!mp_vt_ok(vt)) continue;
        const uint32_t def = mp_ok(o + 0x34u, 4u) ? MEM32(o + 0x30u) : 0u;
        const uint32_t root = mp_ok(o + 0x34u, 4u) ? MEM32(o + 0x34u) : 0u;
        const uint32_t raw_c4 = mp_ok(root, 0xdcu) ? MEM32(root + 0xc4u) : 0u;
        const uint32_t frame = mp_ok(root, 0xdcu) ? MEM32(root + 0xd8u) : 0u;
        const uint32_t entries = mp_ok(root, 0xc4u) ? MEM32(root + 0xc0u) : 0u;
        const int menu = (def == __atomic_load_n(&s_mv_live_menu_def, __ATOMIC_RELAXED));
        fprintf(stderr, "[bs-menuprobe] OBJ obj=0x%08x vt=0x%08x slot_e8=0x%08x def30=0x%08x root34=0x%08x raw_c4=0x%08x frame=0x%08x entries=0x%08x menu=%d tick=%lu\n",
                o, vt, slot, def, root, raw_c4, frame, entries, menu, tick);
        fflush(stderr);
        if (!(menu || (raw_c4 > 0u && raw_c4 < 64u))) continue;
        if (!mp_ok(entries, 0x7cu * (raw_c4 < (uint32_t)BS_MP_ENTRIES ? raw_c4 : (uint32_t)BS_MP_ENTRIES))) continue;
        fprintf(stderr, "[bs-menuprobe] DLIST root=0x%08x menu=%d entries=0x%08x raw_c4=0x%08x frame=0x%08x\n",
                root, menu, entries, raw_c4, frame);
        for (uint32_t j = 0u; j < (uint32_t)BS_MP_ENTRIES && j < raw_c4; ++j) {
            const uint32_t e = entries + j * 0x7cu, ch = MEM32(e);
            const uint32_t cvt = mp_ok(ch, 4u) ? MEM32(ch) : 0u;
            const uint32_t disp = mp_vt_ok(cvt) ? MEM32(cvt + 0x78u) : 0u;
            fprintf(stderr, "[bs-menuprobe] ENTRY j=%lu char=0x%08x vt=0x%08x disp=0x%08x class=%s\n",
                    (unsigned long)j, ch, cvt, disp, mp_class(cvt, disp));
        }
        ++reported;
    }
    fprintf(stderr, "[bs-menuprobe] OBJDUMP-END roots_with_entries=%d tick=%lu\n", reported, tick);
    reg_dump(__atomic_load_n(&s_mp_engine, __ATOMIC_RELAXED));
    reg_swf_residency(tick);   /* Task 4W: same [reg#] family, first sample */
    fflush(stderr);
}
static void bs_mp_alarm(int sig, siginfo_t* info, void* ctx) {
    char buf[512]; char* p = buf; int distinct = 0;
    p = bs_dlistpop_str(p, "[bs-menuprobe] FINAL calls=");
    p = bs_dlistpop_u64(p, (unsigned long long)__atomic_load_n(&s_mp_calls, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " stub=");
    p = bs_dlistpop_u64(p, (unsigned long long)__atomic_load_n(&s_mp_stub, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " advance=");
    p = bs_dlistpop_u64(p, (unsigned long long)__atomic_load_n(&s_mp_adv, __ATOMIC_RELAXED));
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
    for (int i = 0; i < BS_MP_MAX_VT; ++i) {
        const uint32_t vt = __atomic_load_n(&s_mp_vt[i], __ATOMIC_RELAXED);
        const unsigned long long n = __atomic_load_n(&s_mp_vt_n[i], __ATOMIC_RELAXED);
        if (!vt || !n) continue;
        ++distinct;
        p = buf;
        p = bs_dlistpop_str(p, "[bs-menuprobe] DISPATCH vt=");
        p = bs_dlistpop_hex32(p, vt);
        p = bs_dlistpop_str(p, " target=");
        p = bs_dlistpop_hex32(p, __atomic_load_n(&s_mp_vt_target[i], __ATOMIC_RELAXED));
        p = bs_dlistpop_str(p, " n=");
        p = bs_dlistpop_u64(p, n);
        *p++ = '\n';
        (void)!write(2, buf, (size_t)(p - buf));
    }
    p = buf;
    p = bs_dlistpop_str(p, "[bs-menuprobe] DISTINCT_VTS=");
    p = bs_dlistpop_u64(p, (unsigned long long)distinct);
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
    /* Task 2: per-event totals, emitted with the same signal-safe formatter. */
    for (int ev = 0; ev < BS_MV_EVENTS; ++ev) {
        p = buf;
        p = bs_dlistpop_str(p, "[mv#] TOTAL ev=");
        p = bs_dlistpop_str(p, s_mv_names[ev]);
        p = bs_dlistpop_str(p, " n=");
        p = bs_dlistpop_u64(p, __atomic_load_n(&s_mv_n[ev], __ATOMIC_RELAXED));
        p = bs_dlistpop_str(p, " menu=");
        p = bs_dlistpop_u64(p, __atomic_load_n(&s_mv_menu_n[ev], __ATOMIC_RELAXED));
        *p++ = '\n';
        (void)!write(2, buf, (size_t)(p - buf));
    }
    p = buf;
    p = bs_dlistpop_str(p, "[mv#] SUMMARY live_menu_def=");
    p = bs_dlistpop_hex32(p, __atomic_load_n(&s_mv_live_menu_def, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " root_seen=");
    p = bs_dlistpop_u64(p, (unsigned long long)__atomic_load_n(&s_mv_menu_root_seen, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " max_dlcnt=");
    p = bs_dlistpop_u64(p, (unsigned long long)__atomic_load_n(&s_mv_menu_max_dlcnt, __ATOMIC_RELAXED));
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
    /* Task 4W: screen-flow hit table + post-ctor Start counter. */
    sf_alarm_dump();
    /* Task 4n: if the tick dump never happened, still report the ctor census. */
    mn_emit_ctor_line((unsigned long)g_bs_tick_count);
    /* Task 4A': one line per outstanding request + the (caller, name) table. */
    lr_alarm_dump((unsigned long)g_bs_tick_count);
    if (s_mp_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_mp_prev_alarm.sa_sigaction) { s_mp_prev_alarm.sa_sigaction(sig, info, ctx); return; }
    } else if (s_mp_prev_alarm.sa_handler == SIG_IGN) return;
    _exit(128 + sig);
}
static void sample_menupro(X86Cpu* cpu, uint32_t target_vma) {
    if (target_vma == 0x005c8e86u) mp_engine_arrays(cpu);
    else if (target_vma == 0x005d64e6u || target_vma == 0x005ca6feu ||
             target_vma == 0x0102023au || target_vma == 0x005da89cu ||
             target_vma == 0x005c7868u || target_vma == 0x00f9b7e8u) {
        const uint32_t mn_this = MEM32(cpu->esp + 4u);
        mp_add_obj(mn_this);
        if (target_vma == 0x0102023au) {
            mn_add(s_mn_menu_obj, mn_this);
            __atomic_fetch_add(&s_mn_ctor_n, 1ull, __ATOMIC_RELAXED);
            unsigned long long zero = 0ull;
            __atomic_compare_exchange_n(&s_mn_ctor_tick, &zero,
                    (unsigned long long)g_bs_tick_count, 0,
                    __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        } else if (target_vma == 0x005da89cu) {
            mn_add(s_mn_plr_obj, mn_this);
        }
    }
    if (target_vma == k_mp_stub || target_vma == k_mp_advance) mp_dispatch(cpu, target_vma);
    if (!__atomic_exchange_n(&s_mp_alarm_installed, 1, __ATOMIC_ACQ_REL)) {
        struct sigaction sa; memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = bs_mp_alarm;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGALRM, &sa, &s_mp_prev_alarm);
    }
    if ((unsigned long long)g_bs_tick_count >= s_menupro_tick &&
        !__atomic_exchange_n(&s_mp_dumped, 1, __ATOMIC_ACQ_REL))
        mp_dump((unsigned long)g_bs_tick_count);
    /* Task 4W: second residency-only sample at tick 900; mp_dump is not
     * repeated, and an unset BS_MENUPROBE never reaches this line. */
    if ((unsigned long long)g_bs_tick_count >= 900ull &&
        !__atomic_exchange_n(&s_mp_dumped_late, 1, __ATOMIC_ACQ_REL))
        reg_swf_residency((unsigned long)g_bs_tick_count);
}

/* ---- Task 2 BS_MENUPROBE lifecycle events ([mv#]) --------------------------
 * Hooks, all under the existing BS_MENUPROBE=<tick> knob (a tick number):
 *   swfdef  LoadSwfMovie RETURN SITE: call 0x005ca3f2, EAX->EDI at 0x005ca3f7,
 *           stored to wrapper+0x30 at 0x005ca408. The exact return value is
 *           handed to bs_mv_on_swf_return() from thunk_bridge's existing
 *           LoadSwfMovie wrapper (cpu->eax after orig returns); this TU also
 *           decodes the name from the entry arg [esp+8]. The def is captured
 *           into a live table this run; no def VMA is hardcoded.
 *   ctor    UGFxMoviePlayer::InternalConstructor 0x005da89c
 *   init    MovieInit 0x005d5e60; and the LoadMovie RETURN SITE reached via
 *           guest call 0x005d5ee0 (return address 0x005d5ee3), where the
 *           lifted body has just stored LoadMovie's return into player+0x28.
 *   attach  every provable engine movie-array insertion: 0x005ca6fe appends
 *           arg a1 to engine+0x178; 0x005ca678 called with a1 == a0+0x124
 *           appends engine+0x58 to engine+0x124, and the SAME helper called
 *           with a1 == a0+0x148+0x18*i appends it to the nested array whose
 *           count lives at engine+0x160 (0x005cab06). The old single-slot
 *           guard was the blind spot the review found; both are now accepted.
 *           Evidence: build/task2_disasm_reg_full.txt, build/task2_disasm_all.txt.
 *   start   MovieStart 0x005d6274
 *   advance real Advance 0x005d6a2e and the empty +0xe8 stub 0x005da896
 *           (detail= names which one fired)
 *   draw    Scaleform draw 0x0072b2e2 (detail names the target)
 * def/root are the round-33 wrapper layout: obj+0x30 def, obj+0x34 root,
 * root+0xc4 display-list count. Those offsets are meaningful for the movie
 * wrapper/player; other objects may show raw words, so the menu finding keys
 * ONLY on the live def pointer captured from this run's LoadSwfMovie return.
 */
static int mv_is_menu_def(uint32_t def) {
    const uint32_t live = __atomic_load_n(&s_mv_live_menu_def, __ATOMIC_RELAXED);
    return live != 0u && def == live;
}
static void mv_decode_swf_name(uint32_t name_vma, char* out, size_t cap) {
    out[0] = '\0';
    if (cap == 0u || !mp_ok(name_vma, 4u)) return;
    size_t n = 0u;
    /* FGFxEngine::LoadSwfMovie's name arg is a char* in this build
     * (first dword is 0x4746... = "GFx..."), but tolerate UE wide names. */
    const uint32_t first = MEM32(name_vma);
    const int wide = first < 0x100u && mp_ok(name_vma, 8u) && MEM32(name_vma + 4u) < 0x100u;
    if (wide) {
        for (uint32_t k = 0u; k + 1u < cap && mp_ok(name_vma, (uint64_t)(k + 1u) * 4u); ++k) {
            const uint32_t ch = MEM32(name_vma + 4u * k);
            if (!ch) break;
            out[n++] = (ch >= 0x20u && ch < 0x7fu) ? (char)ch : '?';
        }
    } else {
        for (uint32_t k = 0u; k + 1u < cap && mp_ok(name_vma + k, 1u); ++k) {
            const uint32_t ch = MEM8(name_vma + k);
            if (!ch) break;
            out[n++] = (ch >= 0x20u && ch < 0x7fu) ? (char)ch : '?';
        }
    }
    out[n] = '\0';
}
static int mv_name_contains(const char* name, const char* needle) {
    for (const unsigned char* p = (const unsigned char*)name; p && *p; ++p) {
        int k = 0;
        while (needle[k] && p[k] && (unsigned char)needle[k] ==
               ((p[k] >= 'A' && p[k] <= 'Z') ? (unsigned char)(p[k] + 32u) : p[k])) ++k;
        if (!needle[k]) return 1;
    }
    return 0;
}
static int mv_name_is_menu(const char* name) {
    /* ONLY a literal menu/S_UI_MenuTest name from the LoadSwfMovie RETURN
     * table may publish a live key. The caller's LoadMovie name is evidence
     * about the caller, NOT about the returned def, and is never matched. */
    return mv_name_contains(name, "menu");
}
/* root+0xc4 is NOT a count in this build (round-33/GotoFrame samples read
 * pointer-like garbage). The validated GFxDisplayList GArray layout used by
 * walker 0x006f0fb6 is list[0]=entries, list[4]=count; list is the pointer at
 * root+0xc0. Only report "dlcnt" when that path is plausible. */
static int mv_display_count(uint32_t root, uint32_t* count, uint32_t* raw_c4) {
    *count = 0u;
    *raw_c4 = mp_ok(root, 0xc8u) ? MEM32(root + 0xc4u) : 0u;
    if (!mp_ok(root, 0xc4u)) return 0;
    const uint32_t list = MEM32(root + 0xc0u);
    if (!dlclass_plausible(list)) return 0;
    const uint32_t entries = dlclass_rd(list);
    const uint32_t n = dlclass_rd(list + 4u);
    if (n > 4096u) return 0;
    if (n && !dlclass_plausible(entries)) return 0;
    *count = n;
    return 1;
}
static void mv_read_fields(uint32_t obj, uint32_t* def, uint32_t* root,
                           uint32_t* dlcnt, int* count_ok, uint32_t* raw_c4) {
    *def = mp_ok(obj, 0x38u) ? MEM32(obj + 0x30u) : 0u;
    *root = mp_ok(obj, 0x38u) ? MEM32(obj + 0x34u) : 0u;
    *count_ok = mv_display_count(*root, dlcnt, raw_c4);
}
static void mv_note_menu(uint32_t def, uint32_t root, uint32_t dlcnt, int count_ok) {
    if (!mv_is_menu_def(def)) return;
    if (root) {
        __atomic_store_n(&s_mv_menu_root, root, __ATOMIC_RELAXED);
        __atomic_store_n(&s_mv_menu_root_seen, 1, __ATOMIC_RELAXED);
    }
    if (!count_ok) return;
    uint32_t max = __atomic_load_n(&s_mv_menu_max_dlcnt, __ATOMIC_RELAXED);
    while (dlcnt > max && !__atomic_compare_exchange_n(&s_mv_menu_max_dlcnt, &max,
            dlcnt, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { /* retry */ }
}
static void mv_publish_menu_def(uint32_t def, const char* name, const char* source);
static void mv_emit(int ev, uint32_t obj, uint32_t def, uint32_t root,
                    uint32_t dlcnt, int count_ok, uint32_t raw_c4,
                    uint32_t detail, const char* name) {
    __atomic_fetch_add(&s_mv_n[ev], 1ull, __ATOMIC_RELAXED);
    if (mv_is_menu_def(def))
        __atomic_fetch_add(&s_mv_menu_n[ev], 1ull, __ATOMIC_RELAXED);
    mv_note_menu(def, root, dlcnt, count_ok);
    if (obj) mp_add_obj(obj);
    const char* suffix = (name && *name) ? name : "";
    if (count_ok)
        fprintf(stderr,
                "[mv#] ev=%s obj=0x%08x vptr=0x%08x def=0x%08x root=0x%08x "
                "dlcnt=%lu detail=0x%08x%s%s tick=%lu\n",
                s_mv_names[ev], obj, mp_ok(obj, 4u) ? MEM32(obj) : 0u,
                def, root, (unsigned long)dlcnt, detail,
                *suffix ? " name=" : "", suffix, (unsigned long)g_bs_tick_count);
    else
        fprintf(stderr,
                "[mv#] ev=%s obj=0x%08x vptr=0x%08x def=0x%08x root=0x%08x "
                "dlcnt=NA raw_c4=0x%08x detail=0x%08x%s%s tick=%lu\n",
                s_mv_names[ev], obj, mp_ok(obj, 4u) ? MEM32(obj) : 0u,
                def, root, raw_c4, detail,
                *suffix ? " name=" : "", suffix, (unsigned long)g_bs_tick_count);
    fflush(stderr);
}
static void mv_emit_derived(int ev, uint32_t obj, uint32_t detail) {
    uint32_t def = 0u, root = 0u, dlcnt = 0u, raw_c4 = 0u;
    int count_ok = 0;
    mv_read_fields(obj, &def, &root, &dlcnt, &count_ok, &raw_c4);
    mv_emit(ev, obj, def, root, dlcnt, count_ok, raw_c4, detail, NULL);
}
/* Scan every engine movie array, including the nested +0x148/+0x160 target,
 * and say explicitly whether this run's live menu def is present. Called on
 * each second and at each insertion site, so a false "no attach" is visible
 * as a nonzero count with a missing menu hit. */
static void mv_engine_arrays(uint32_t engine, const char* where) {
    if (!mp_ok(engine, 0x180u)) return;
    const uint32_t live = __atomic_load_n(&s_mv_live_menu_def, __ATOMIC_RELAXED);
    static const uint16_t data_off[3] = { 0x124u, 0x178u, 0x148u };
    static const uint16_t count_off[3] = { 0x128u, 0x17cu, 0x160u };
    for (int idx = 0; idx < 3; ++idx) {
        const uint32_t data_ptr = MEM32(engine + data_off[idx]);
        uint32_t count = MEM32(engine + count_off[idx]);
        if (count > 64u) count = 64u;
        int found = 0; uint32_t menu_obj = 0u, menu_root = 0u, menu_dlcnt = 0u;
        int menu_count_ok = 0; uint32_t menu_raw_c4 = 0u;
        if (mp_ok(data_ptr, (uint64_t)count * 4u)) {
            for (uint32_t i = 0u; i < count; ++i) {
                uint32_t obj = 0u;
                if (idx < 2) obj = MEM32(data_ptr + 4u * i);
                else {
                    const uint32_t rec = data_ptr + 0x18u * i;
                    if (!mp_ok(rec, 8u)) continue;
                    obj = MEM32(rec);
                    const uint32_t nested_n = MEM32(rec + 4u);
                    if (!nested_n || !mp_ok(obj, 4u)) continue;
                }
                uint32_t def = 0u, root = 0u, dlcnt = 0u, raw_c4 = 0u;
                int count_ok = 0;
                mv_read_fields(obj, &def, &root, &dlcnt, &count_ok, &raw_c4);
                if (live && def == live) {
                    found = 1; menu_obj = obj; menu_root = root; menu_dlcnt = dlcnt;
                    menu_count_ok = count_ok; menu_raw_c4 = raw_c4;
                    mv_note_menu(def, root, dlcnt, count_ok);
                }
            }
        }
        if (menu_count_ok)
            fprintf(stderr,
                    "[mv#] ARRAY where=%s idx=%d data=0x%08x n=%lu live=0x%08x "
                    "menu_found=%d menu_obj=0x%08x root=0x%08x dlcnt=%lu tick=%lu\n",
                    where, idx, data_ptr, (unsigned long)count, live, found,
                    menu_obj, menu_root, (unsigned long)menu_dlcnt,
                    (unsigned long)g_bs_tick_count);
        else
            fprintf(stderr,
                    "[mv#] ARRAY where=%s idx=%d data=0x%08x n=%lu live=0x%08x "
                    "menu_found=%d menu_obj=0x%08x root=0x%08x dlcnt=NA raw_c4=0x%08x tick=%lu\n",
                    where, idx, data_ptr, (unsigned long)count, live, found,
                    menu_obj, menu_root, menu_raw_c4,
                    (unsigned long)g_bs_tick_count);
        fflush(stderr);
    }
}
/* One line per wall-clock second: does the captured menu def have a live root,
 * and is its VALIDATED display-list count above zero? The second is claimed
 * by CAS so several guest threads cannot print the same second. */
static void mv_second_sample(void) {
    const uint64_t now_sec = fence_now_us() / 1000000ull;
    uint64_t prev = __atomic_load_n(&s_mv_last_sec, __ATOMIC_RELAXED);
    if (now_sec <= prev) return;
    if (!__atomic_compare_exchange_n(&s_mv_last_sec, &prev, now_sec, 0,
            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    const uint32_t live = __atomic_load_n(&s_mv_live_menu_def, __ATOMIC_RELAXED);
    uint32_t menu_obj = 0u, root = 0u, dlcnt = 0u, raw_c4 = 0u;
    int count_ok = 0;
    for (int i = 0; i < BS_MP_MAX_OBJS; ++i) {
        const uint32_t o = __atomic_load_n(&s_mp_obj[i], __ATOMIC_RELAXED);
        if (!o) continue;
        uint32_t def = 0u, r = 0u, d = 0u, rc = 0u;
        int ok = 0;
        mv_read_fields(o, &def, &r, &d, &ok, &rc);
        if (!mv_is_menu_def(def)) continue;
        menu_obj = o; root = r; dlcnt = d; count_ok = ok; raw_c4 = rc;
        break;
    }
    if (!menu_obj) {
        root = __atomic_load_n(&s_mv_menu_root, __ATOMIC_RELAXED);
        dlcnt = __atomic_load_n(&s_mv_menu_max_dlcnt, __ATOMIC_RELAXED);
        count_ok = dlcnt != 0u;
    }
    if (count_ok)
        fprintf(stderr,
                "[mv#] sec=%llu menu_def=0x%08x menu_obj=0x%08x root_exists=%d "
                "root=0x%08x dlcnt=%lu max_dlcnt=%lu menu_ctor=%llu menu_attach=%llu "
                "menu_start=%llu tick=%lu\n",
                (unsigned long long)now_sec, live, menu_obj, root ? 1 : 0, root,
                (unsigned long)dlcnt,
                (unsigned long)__atomic_load_n(&s_mv_menu_max_dlcnt, __ATOMIC_RELAXED),
                __atomic_load_n(&s_mv_menu_n[BS_MV_CTOR], __ATOMIC_RELAXED),
                __atomic_load_n(&s_mv_menu_n[BS_MV_ATTACH], __ATOMIC_RELAXED),
                __atomic_load_n(&s_mv_menu_n[BS_MV_START], __ATOMIC_RELAXED),
                (unsigned long)g_bs_tick_count);
    else
        fprintf(stderr,
                "[mv#] sec=%llu menu_def=0x%08x menu_obj=0x%08x root_exists=%d "
                "root=0x%08x dlcnt=NA raw_c4=0x%08x max_dlcnt=%lu menu_ctor=%llu "
                "menu_attach=%llu menu_start=%llu tick=%lu\n",
                (unsigned long long)now_sec, live, menu_obj, root ? 1 : 0, root,
                raw_c4,
                (unsigned long)__atomic_load_n(&s_mv_menu_max_dlcnt, __ATOMIC_RELAXED),
                __atomic_load_n(&s_mv_menu_n[BS_MV_CTOR], __ATOMIC_RELAXED),
                __atomic_load_n(&s_mv_menu_n[BS_MV_ATTACH], __ATOMIC_RELAXED),
                __atomic_load_n(&s_mv_menu_n[BS_MV_START], __ATOMIC_RELAXED),
                (unsigned long)g_bs_tick_count);
    fflush(stderr);
}
static void mv_publish_menu_def(uint32_t def, const char* name, const char* source) {
    if (!def || mv_is_menu_def(def)) return;
    uint32_t expected = 0u;
    if (__atomic_compare_exchange_n(&s_mv_live_menu_def, &expected, def, 0,
            __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        fprintf(stderr, "[mv#] LIVE_MENU_DEF def=0x%08x name=%s source=%s\n",
                def, name, source);
}
static void mv_swf_return(uint32_t def) {
    const uint32_t wrapper = s_mv_swf_wrapper;
    if (!def) return;
    __atomic_fetch_add(&s_mv_n[BS_MV_SWFDEF], 1ull, __ATOMIC_RELAXED);
    fprintf(stderr, "[mv#] ev=swfdef def=0x%08x name=%s wrapper=0x%08x tick=%lu\n",
            def, s_mv_swf_name, wrapper, (unsigned long)g_bs_tick_count);
    fflush(stderr);
    for (int i = 0; i < BS_MV_SWFS; ++i) {
        if (__atomic_load_n(&s_mv_swf_defs[i], __ATOMIC_RELAXED) == def) return;
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&s_mv_swf_defs[i], &expected, def, 0,
                __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            snprintf(s_mv_swf_names[i], sizeof(s_mv_swf_names[i]), "%s", s_mv_swf_name);
            if (mv_name_is_menu(s_mv_swf_name)) mv_publish_menu_def(def, s_mv_swf_name, "swf-name");
            return;
        }
    }
}

/* ---- Task 4A' BS_MENUPROBE: every LoadMovie / LoadSwfMovie request ([lr#]) ----
 * Extends the existing BS_MENUPROBE=<tick> knob; no new env var and no new
 * env gate, so an unset knob leaves this group completely silent.
 *
 * ENTRY: x86_call into LoadMovie 0x005ca20c / LoadSwfMovie 0x005c9c5c. At that
 * point cpu->esp[0] is the guest caller return address and [esp+8] is the
 * requested name. OUTCOME: the two existing return observations - the exact
 * LoadSwfMovie handoff (bs_mv_on_swf_return, thunk_bridge.c:3986) and the
 * LoadMovie return site (caller 0x005d5ee3, player+0x28). An entry into the
 * cxa_throw thunk 0x01404cc6 while a request is open records the exception's
 * format/class/name strings. A request that never returns is closed at
 * SIGALRM as pending (or throw when a throw was seen).
 *
 * One [lr#] req line is emitted per request at its outcome, then the alarm
 * prints [lr#] SUMMARY and one [lr#] PAIR line per distinct (kind, caller,
 * name). Slots are filled while state=1 and published with a release store of
 * state=2; they close with state=3. The SIGALRM dumper never locks and owns
 * pending slots with CAS 2->3; all of its output uses the signal-safe
 * bs_dlistpop_* formatters and write(2).
 */
enum { BS_LR_SLOTS = 96 };
enum { LR_PENDING = 0, LR_DEF = 1, LR_THROW = 2, LR_NULL = 3 };
typedef struct {
    volatile uint32_t state;     /* 0 free, 1 filling, 2 open, 3 closed */
    uint32_t kind;               /* 0 = LoadMovie, 1 = LoadSwfMovie */
    uint32_t caller;             /* guest return address at entry */
    uint32_t seq;
    char name[64];
    volatile uint32_t outcome;
    uint32_t ret;                /* raw return value (wrapper for LoadMovie) */
    uint32_t def;                /* movie def when known (wrapper+0x30 for LoadMovie) */
    volatile uint32_t thrown;
    char throw_msg[96];
} BsLoadRequest;
static BsLoadRequest s_lr[BS_LR_SLOTS];
static volatile uint32_t s_lr_seq = 0u;
static volatile unsigned long long s_lr_dropped = 0ull;
static __thread int s_lr_lm_slot = -1, s_lr_swf_slot = -1;
static __thread uint32_t s_lr_throw_seq = 0u;
static __thread char s_lr_throw_msg[96];

static const char* lr_kind_name(uint32_t kind) { return kind ? "LoadSwfMovie" : "LoadMovie"; }
static const char* lr_outcome_name(uint32_t out) {
    switch (out) {
    case LR_DEF: return "def";
    case LR_THROW: return "throw";
    case LR_NULL: return "null";
    default: return "pending";
    }
}
static int lr_name_eq(const char* a, const char* b) {
    while (*a && *b) { if (*a != *b) return 0; ++a; ++b; }
    return *a == *b;
}
static void lr_emit_line(const BsLoadRequest* r, unsigned long tick) {
    const uint32_t out = __atomic_load_n(&r->outcome, __ATOMIC_RELAXED);
    char msg[132];
    msg[0] = '\0';
    if (out == LR_THROW && r->throw_msg[0])
        snprintf(msg, sizeof(msg), " msg='%s'", r->throw_msg);
    fprintf(stderr,
            "[lr#] req seq=%lu kind=%s caller=0x%08x name='%s' outcome=%s "
            "ret=0x%08x def=0x%08x%s%s%s tick=%lu\n",
            (unsigned long)r->seq, lr_kind_name(r->kind), r->caller, r->name,
            lr_outcome_name(out), r->ret, r->def,
            mv_name_contains(r->name, "menu") ? " menu=1" : "",
            __atomic_load_n(&r->thrown, __ATOMIC_RELAXED) ? " throw_seen=1" : "",
            msg, tick);
    fflush(stderr);
}
static void lr_begin(uint32_t kind, uint32_t caller, const char* name) {
    const uint32_t seq = __atomic_add_fetch(&s_lr_seq, 1u, __ATOMIC_RELAXED);
    for (int i = 0; i < BS_LR_SLOTS; ++i) {
        uint32_t expected = 0u;
        if (!__atomic_compare_exchange_n(&s_lr[i].state, &expected, 1u, 0,
                __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) continue;
        BsLoadRequest* r = &s_lr[i];
        r->kind = kind; r->caller = caller; r->seq = seq;
        snprintf(r->name, sizeof(r->name), "%s", name ? name : "");
        r->outcome = LR_PENDING; r->ret = 0u; r->def = 0u;
        r->thrown = 0u; r->throw_msg[0] = '\0';
        __atomic_store_n(&r->state, 2u, __ATOMIC_RELEASE);
        if (kind) s_lr_swf_slot = i; else s_lr_lm_slot = i;
        return;
    }
    __atomic_fetch_add(&s_lr_dropped, 1ull, __ATOMIC_RELAXED);
}
static void lr_finish(int slot, uint32_t outcome, uint32_t ret, uint32_t def,
                      const char* msg, unsigned long tick) {
    if (slot < 0 || slot >= BS_LR_SLOTS) return;
    BsLoadRequest* r = &s_lr[slot];
    if (__atomic_load_n(&r->state, __ATOMIC_ACQUIRE) != 2u) return;
    r->ret = ret;
    r->def = def;
    if (outcome == LR_THROW && msg && *msg)
        snprintf(r->throw_msg, sizeof(r->throw_msg), "%s", msg);
    __atomic_store_n(&r->outcome, outcome, __ATOMIC_RELEASE);
    __atomic_store_n(&r->state, 3u, __ATOMIC_RELEASE);
    if (slot == s_lr_lm_slot) s_lr_lm_slot = -1;
    if (slot == s_lr_swf_slot) s_lr_swf_slot = -1;
    lr_emit_line(r, tick);
}
/* cxa_throw entry: record the same three strings thunk_cxa_throw prints, so
 * the request line names the failed lookup rather than just saying "0". */
static void lr_on_throw(X86Cpu* cpu) {
    if (!s_menupro) return;
    char msg[96];
    msg[0] = '\0';
    if (mp_ok(cpu ? cpu->ebp : 0u, 0x18u)) {
        char fmt[48], cls[32], nam[48];
        mv_decode_swf_name(MEM32(cpu->ebp + 8u), fmt, sizeof(fmt));
        mv_decode_swf_name(MEM32(cpu->ebp + 12u), cls, sizeof(cls));
        mv_decode_swf_name(MEM32(cpu->ebp + 20u), nam, sizeof(nam));
        snprintf(msg, sizeof(msg), "%s|%s|%s", fmt, cls, nam);
    }
    /* LoadSwfMovie is nested inside LoadMovie (caller 0x005ca3f7), so it is
     * the innermost pending request on this guest thread. */
    const int slot = s_lr_swf_slot >= 0 ? s_lr_swf_slot : s_lr_lm_slot;
    if (slot < 0) return;
    BsLoadRequest* r = &s_lr[slot];
    if (__atomic_load_n(&r->state, __ATOMIC_ACQUIRE) != 2u) return;
    snprintf(r->throw_msg, sizeof(r->throw_msg), "%s", msg);
    __atomic_store_n(&r->thrown, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_lr_throw_seq, r->seq, __ATOMIC_RELAXED);
    snprintf(s_lr_throw_msg, sizeof(s_lr_throw_msg), "%s", msg);
}
static void lr_on_swf_return(uint32_t def) {
    const uint32_t seen = __atomic_load_n(&s_lr_throw_seq, __ATOMIC_RELAXED);
    const uint32_t out = def ? LR_DEF : (seen ? LR_THROW : LR_NULL);
    lr_finish(s_lr_swf_slot, out, def, def, def ? NULL : s_lr_throw_msg,
              (unsigned long)g_bs_tick_count);
    __atomic_store_n(&s_lr_throw_seq, 0u, __ATOMIC_RELAXED);
    s_lr_throw_msg[0] = '\0';
}
static void lr_on_lm_return(uint32_t ret, uint32_t def, unsigned long tick) {
    const uint32_t seen = __atomic_load_n(&s_lr_throw_seq, __ATOMIC_RELAXED);
    const uint32_t out = ret ? LR_DEF : (seen ? LR_THROW : LR_NULL);
    lr_finish(s_lr_lm_slot, out, ret, def, ret ? NULL : s_lr_throw_msg, tick);
    __atomic_store_n(&s_lr_throw_seq, 0u, __ATOMIC_RELAXED);
    s_lr_throw_msg[0] = '\0';
}
/* SIGALRM side: close requests that never returned and emit their one line,
 * then a summary table of distinct (kind, caller, name) pairs. */
static void lr_alarm_dump(unsigned long tick) {
    char buf[512];
    char* p;
    unsigned long long n_def = 0ull, n_throw = 0ull, n_null = 0ull,
                       n_pending = 0ull, n_menu = 0ull, n_total = 0ull;
    for (int i = 0; i < BS_LR_SLOTS; ++i) {
        BsLoadRequest* r = &s_lr[i];
        if (__atomic_load_n(&r->state, __ATOMIC_ACQUIRE) != 2u) continue;
        uint32_t expected = 2u;
        if (!__atomic_compare_exchange_n(&r->state, &expected, 3u, 0,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) continue;
        uint32_t out = __atomic_load_n(&r->outcome, __ATOMIC_RELAXED);
        if (out == LR_PENDING && __atomic_load_n(&r->thrown, __ATOMIC_RELAXED))
            __atomic_store_n(&r->outcome, LR_THROW, __ATOMIC_RELAXED);
        out = __atomic_load_n(&r->outcome, __ATOMIC_RELAXED);
        p = buf;
        p = bs_dlistpop_str(p, "[lr#] req seq=");
        p = bs_dlistpop_u64(p, r->seq);
        p = bs_dlistpop_str(p, " kind=");
        p = bs_dlistpop_str(p, lr_kind_name(r->kind));
        p = bs_dlistpop_str(p, " caller=");
        p = bs_dlistpop_hex32(p, r->caller);
        p = bs_dlistpop_str(p, " name='");
        p = bs_dlistpop_str(p, r->name);
        p = bs_dlistpop_str(p, "' outcome=");
        p = bs_dlistpop_str(p, lr_outcome_name(out));
        p = bs_dlistpop_str(p, " ret=");
        p = bs_dlistpop_hex32(p, r->ret);
        p = bs_dlistpop_str(p, " def=");
        p = bs_dlistpop_hex32(p, r->def);
        if (mv_name_contains(r->name, "menu")) p = bs_dlistpop_str(p, " menu=1");
        if (__atomic_load_n(&r->thrown, __ATOMIC_RELAXED))
            p = bs_dlistpop_str(p, " throw_seen=1");
        if (out == LR_THROW) {
            p = bs_dlistpop_str(p, " msg='");
            p = bs_dlistpop_str(p, r->throw_msg);
            p = bs_dlistpop_str(p, "'");
        }
        p = bs_dlistpop_str(p, " tick=");
        p = bs_dlistpop_u64(p, tick);
        *p++ = '\n';
        (void)!write(2, buf, (size_t)(p - buf));
    }
    for (int i = 0; i < BS_LR_SLOTS; ++i) {
        const BsLoadRequest* r = &s_lr[i];
        const uint32_t st = __atomic_load_n(&r->state, __ATOMIC_ACQUIRE);
        if (st != 2u && st != 3u) continue;
        ++n_total;
        if (mv_name_contains(r->name, "menu")) ++n_menu;
        switch (__atomic_load_n(&r->outcome, __ATOMIC_RELAXED)) {
        case LR_DEF: ++n_def; break;
        case LR_THROW: ++n_throw; break;
        case LR_NULL: ++n_null; break;
        default: ++n_pending; break;
        }
    }
    p = buf;
    p = bs_dlistpop_str(p, "[lr#] SUMMARY requests=");
    p = bs_dlistpop_u64(p, n_total);
    p = bs_dlistpop_str(p, " def=");
    p = bs_dlistpop_u64(p, n_def);
    p = bs_dlistpop_str(p, " throw=");
    p = bs_dlistpop_u64(p, n_throw);
    p = bs_dlistpop_str(p, " null=");
    p = bs_dlistpop_u64(p, n_null);
    p = bs_dlistpop_str(p, " pending=");
    p = bs_dlistpop_u64(p, n_pending);
    p = bs_dlistpop_str(p, " menu=");
    p = bs_dlistpop_u64(p, n_menu);
    p = bs_dlistpop_str(p, " dropped=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_lr_dropped, __ATOMIC_RELAXED));
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
    for (int i = 0; i < BS_LR_SLOTS; ++i) {
        const BsLoadRequest* r = &s_lr[i];
        uint32_t st = __atomic_load_n(&r->state, __ATOMIC_ACQUIRE);
        if (st != 2u && st != 3u) continue;
        int duplicate = 0;
        for (int j = 0; j < i; ++j) {
            const BsLoadRequest* q = &s_lr[j];
            uint32_t qs = __atomic_load_n(&q->state, __ATOMIC_ACQUIRE);
            if (qs != 2u && qs != 3u) continue;
            if (q->kind == r->kind && q->caller == r->caller &&
                lr_name_eq(q->name, r->name)) { duplicate = 1; break; }
        }
        if (duplicate) continue;
        unsigned long long n = 0ull, d = 0ull, t = 0ull, z = 0ull, pe = 0ull;
        for (int j = 0; j < BS_LR_SLOTS; ++j) {
            const BsLoadRequest* q = &s_lr[j];
            uint32_t qs = __atomic_load_n(&q->state, __ATOMIC_ACQUIRE);
            if (qs != 2u && qs != 3u) continue;
            if (q->kind != r->kind || q->caller != r->caller ||
                !lr_name_eq(q->name, r->name)) continue;
            ++n;
            switch (__atomic_load_n(&q->outcome, __ATOMIC_RELAXED)) {
            case LR_DEF: ++d; break;
            case LR_THROW: ++t; break;
            case LR_NULL: ++z; break;
            default: ++pe; break;
            }
        }
        p = buf;
        p = bs_dlistpop_str(p, "[lr#] PAIR kind=");
        p = bs_dlistpop_str(p, lr_kind_name(r->kind));
        p = bs_dlistpop_str(p, " caller=");
        p = bs_dlistpop_hex32(p, r->caller);
        p = bs_dlistpop_str(p, " name='");
        p = bs_dlistpop_str(p, r->name);
        p = bs_dlistpop_str(p, "' n=");
        p = bs_dlistpop_u64(p, n);
        p = bs_dlistpop_str(p, " def=");
        p = bs_dlistpop_u64(p, d);
        p = bs_dlistpop_str(p, " throw=");
        p = bs_dlistpop_u64(p, t);
        p = bs_dlistpop_str(p, " null=");
        p = bs_dlistpop_u64(p, z);
        p = bs_dlistpop_str(p, " pending=");
        p = bs_dlistpop_u64(p, pe);
        p = bs_dlistpop_str(p, " menu=");
        p = bs_dlistpop_u64(p, (unsigned long long)(mv_name_contains(r->name, "menu") ? 1 : 0));
        *p++ = '\n';
        (void)!write(2, buf, (size_t)(p - buf));
    }
}


/* ---- Task 4F BS_MENUPROBE: engine movie-array entry census ([reg#]) ----------
 * Reuses the BS_MENUPROBE=<tick> knob; unset stays silent. At the existing
 * probe tick this dumps the three arrays read by rounds 33/34 (+0x124/+0x128,
 * +0x178/+0x17c, +0x148/+0x160) plus the real TArray header at +0x160/+0x164
 * (build/task2_disasm_all.txt:1632031 shows 0x5ca678 treating +0x148 as a
 * data-pointer/count pair, so the round-34 0x18 stride is kept but labelled).
 * No FName decoder exists in this TU: raw words are printed verbatim; only
 * char* fields already decoded by mv_decode_swf_name are named. The [lr#]
 * census names recorded so far are printed above the entries and matched
 * exactly against any decoded string.
 */
static int reg_ascii_at(uint32_t vma, char* out, size_t cap) {
    char decoded[64];
    size_t k;
    if (!mp_ok(vma, 4u)) return 0;
    mv_decode_swf_name(vma, decoded, sizeof(decoded));
    if (!((decoded[0] >= 'A' && decoded[0] <= 'Z') ||
          (decoded[0] >= 'a' && decoded[0] <= 'z') || decoded[0] == '_')) return 0;
    for (k = 1u; decoded[k]; ++k) {
        const char ch = decoded[k];
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
              (ch >= '0' && ch <= '9') || ch == '_' || ch == '.' ||
              ch == ':' || ch == '/' || ch == '-')) return 0;
    }
    if (k < 4u) return 0;
    snprintf(out, cap, "%s", decoded);
    return 1;
}
static void reg_emit_entry(int idx, uint32_t i, uint32_t ptr, unsigned long tick) {
    if (!mp_ok(ptr, 0x18u)) {
        fprintf(stderr, "[reg#] tick=%lu idx=%d i=%lu ptr=0x%08x BAD\n",
                tick, idx, (unsigned long)i, ptr);
        return;
    }
    fprintf(stderr, "[reg#] tick=%lu idx=%d i=%lu ptr=0x%08x words=0x%08x,0x%08x,0x%08x,0x%08x,0x%08x,0x%08x",
            tick, idx, (unsigned long)i, ptr,
            MEM32(ptr), MEM32(ptr + 4u), MEM32(ptr + 8u),
            MEM32(ptr + 12u), MEM32(ptr + 16u), MEM32(ptr + 20u));
    int shown = 0;
    for (uint32_t off = 0u; off < 0x40u; off += 4u) {
        char name[64];
        if (!reg_ascii_at(mp_ok(ptr + off, 4u) ? MEM32(ptr + off) : 0u,
                          name, sizeof(name))) continue;
        int lr_slot = -1;
        for (int j = 0; j < BS_LR_SLOTS; ++j) {
            const BsLoadRequest* r = &s_lr[j];
            const uint32_t st = __atomic_load_n(&r->state, __ATOMIC_ACQUIRE);
            if ((st == 2u || st == 3u) && lr_name_eq(r->name, name)) { lr_slot = j; break; }
        }
        fprintf(stderr, " str+0x%02x='%s' lr=%d", off, name, lr_slot);
        /* ponytail: three strings per entry is enough to spot a name; extend if a
         * real field is ever found deeper than +0x3c. */
        if (++shown >= 3) break;
    }
    fprintf(stderr, "\n");
    fflush(stderr);
}
static void reg_dump(uint32_t engine) {
    const unsigned long tick = (unsigned long)g_bs_tick_count;
    if (!mp_ok(engine, 0x180u)) {
        fprintf(stderr, "[reg#] tick=%lu ENGINE_BAD=0x%08x\n", tick, engine);
        return;
    }
    fprintf(stderr,
            "[reg#] HEAD tick=%lu engine=0x%08x h124=0x%08x/0x%08x h178=0x%08x/0x%08x "
            "h148=0x%08x/0x%08x h160=0x%08x/0x%08x\n",
            tick, engine, MEM32(engine + 0x124u), MEM32(engine + 0x128u),
            MEM32(engine + 0x178u), MEM32(engine + 0x17cu),
            MEM32(engine + 0x148u), MEM32(engine + 0x14cu),
            MEM32(engine + 0x160u), MEM32(engine + 0x164u));
    char known[1024];
    size_t used = 0u;
    int n_known = 0;
    known[0] = '\0';
    for (int i = 0; i < BS_LR_SLOTS; ++i) {
        const BsLoadRequest* r = &s_lr[i];
        const uint32_t st = __atomic_load_n(&r->state, __ATOMIC_ACQUIRE);
        if ((st != 2u && st != 3u) || !r->name[0] || strstr(known, r->name)) continue;
        const int written = snprintf(known + used, sizeof(known) - used,
                                     "%s'%s'", used ? "|" : "", r->name);
        if (written < 0 || (size_t)written >= sizeof(known) - used) break;
        used += (size_t)written;
        ++n_known;
    }
    fprintf(stderr, "[reg#] KNOWN tick=%lu n=%d %s\n", tick, n_known, known);
    static const uint16_t data_off[4] = { 0x124u, 0x178u, 0x148u, 0x160u };
    static const uint16_t count_off[4] = { 0x128u, 0x17cu, 0x160u, 0x164u };
    static const char* const kind[4] = { "ptr4", "ptr4", "r34-stride18", "tarray4" };
    for (int idx = 0; idx < 4; ++idx) {
        const uint32_t data = MEM32(engine + data_off[idx]);
        const uint32_t raw_n = MEM32(engine + count_off[idx]);
        const uint32_t n = raw_n > 16u ? 16u : raw_n;   /* ponytail: cap one screen per array */
        fprintf(stderr, "[reg#] ARRAY tick=%lu idx=%d kind=%s data=0x%08x n_raw=0x%08x n=%lu\n",
                tick, idx, kind[idx], data, raw_n, (unsigned long)n);
        if (!n || !mp_ok(data, (uint64_t)n * (idx == 2 ? 0x18u : 4u))) continue;
        for (uint32_t i = 0u; i < n; ++i) {
            const uint32_t ptr = idx == 2 ? data + 0x18u * i : MEM32(data + 4u * i);
            reg_emit_entry(idx, i, ptr, tick);
        }
    }
    fflush(stderr);
}

/* ---- Task 4W: [sf#] screen-flow census, [st#] post-ctor Start, [reg#] SWFRES --
 * All three append to the existing BS_MENUPROBE group. No new framework, no
 * heap walk: residency is read from the engine movie arrays already decoded by
 * reg_dump(), the LoadSwfMovie return defs already held in s_mv_swf_defs[], and
 * the wrapper objects already collected in s_mp_obj[]. */
static void sample_sf(X86Cpu* cpu, uint32_t target_vma) {
    if (!s_menupro) return;
    for (int i = 0; i < BS_SF_SLOTS; ++i) {
        if (target_vma != k_sf_addr[i]) continue;
        const unsigned long long n =
            __atomic_fetch_add(&s_sf_n[i], 1ull, __ATOMIC_RELAXED) + 1ull;
        const unsigned long long eid =
            __atomic_fetch_add(&s_sf_event, 1ull, __ATOMIC_RELAXED) + 1ull;
        const uint32_t caller =
            cpu->esp <= g_x86_arena.stack_top ? MEM32(cpu->esp) : 0u;
        const uint32_t a0 =
            cpu->esp <= g_x86_arena.stack_top ? MEM32(cpu->esp + 4u) : 0u;
        if (n == 1ull) {
            __atomic_store_n(&s_sf_first_tick[i], (unsigned long long)g_bs_tick_count,
                             __ATOMIC_RELAXED);
            __atomic_store_n(&s_sf_first_eid[i], eid, __ATOMIC_RELAXED);
            __atomic_store_n(&s_sf_first_caller[i], caller, __ATOMIC_RELAXED);
        }
        if (n <= 4ull)
            fprintf(stderr,
                    "[sf#] hit=%llu fn=0x%08x tick=%lu eid=%llu caller=0x%08x a0=0x%08x\n",
                    n, target_vma, (unsigned long)g_bs_tick_count, eid, caller, a0);
        break;
    }
    if (target_vma == 0x0102023au || target_vma == 0x005da89cu)
        __atomic_store_n(&s_sf_ctor_seen, 1ull, __ATOMIC_RELAXED);
    else if (target_vma == 0x005d6274u &&
             __atomic_load_n(&s_sf_ctor_seen, __ATOMIC_RELAXED))
        __atomic_fetch_add(&s_sf_start_after_ctor, 1ull, __ATOMIC_RELAXED);
}

static void sf_alarm_dump(void) {
    char buf[512]; char* p = buf;
    unsigned long long total = 0ull;
    for (int i = 0; i < BS_SF_SLOTS; ++i)
        total += __atomic_load_n(&s_sf_n[i], __ATOMIC_RELAXED);
    p = bs_dlistpop_str(p, "[sf#] SUMMARY slots=");
    p = bs_dlistpop_u64(p, (unsigned long long)BS_SF_SLOTS);
    p = bs_dlistpop_str(p, " total=");
    p = bs_dlistpop_u64(p, total);
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
    for (int i = 0; i < BS_SF_SLOTS; ++i) {
        p = buf;
        p = bs_dlistpop_str(p, "[sf#] fn=");
        p = bs_dlistpop_hex32(p, k_sf_addr[i]);
        p = bs_dlistpop_str(p, " name=");
        p = bs_dlistpop_str(p, k_sf_name[i]);
        p = bs_dlistpop_str(p, " hits=");
        p = bs_dlistpop_u64(p, __atomic_load_n(&s_sf_n[i], __ATOMIC_RELAXED));
        p = bs_dlistpop_str(p, " first_eid=");
        p = bs_dlistpop_u64(p, __atomic_load_n(&s_sf_first_eid[i], __ATOMIC_RELAXED));
        p = bs_dlistpop_str(p, " first_tick=");
        p = bs_dlistpop_u64(p, __atomic_load_n(&s_sf_first_tick[i], __ATOMIC_RELAXED));
        p = bs_dlistpop_str(p, " first_caller=");
        p = bs_dlistpop_hex32(p, __atomic_load_n(&s_sf_first_caller[i], __ATOMIC_RELAXED));
        *p++ = '\n';
        (void)!write(2, buf, (size_t)(p - buf));
    }
    p = buf;
    p = bs_dlistpop_str(p, "[st#] menu_ctor=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_mn_ctor_n, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " plr_ctor=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_mv_n[BS_MV_CTOR], __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " start_total=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_mv_n[BS_MV_START], __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " start_after_ctor=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_sf_start_after_ctor, __ATOMIC_RELAXED));
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
}

static void reg_swf_residency(unsigned long tick) {
    const uint32_t engine = __atomic_load_n(&s_mp_engine, __ATOMIC_RELAXED);
    static const uint16_t d_off[4] = { 0x124u, 0x178u, 0x148u, 0x160u };
    static const uint16_t c_off[4] = { 0x128u, 0x17cu, 0x14cu, 0x164u };
    static const char* const kind[4] = { "124", "178", "148", "160" };
    /* mv_name_contains lowercases the haystack, so needles must be lowercase. */
    static const char* const target[4] = {
        "mainmenu_inworld_data_nov05", "pressstart_inworld_dec07_data",
        "certutilityscreen_dec01_data", "intfonts_data"
    };
    static const char* const target_label[4] = {
        "MainMenu_InWorld_Data_Nov05", "PressStart_InWorld_Dec07_Data",
        "CertUtilityScreen_Dec01_Data", "INTFonts_Data"
    };
    int hit[4] = { 0, 0, 0, 0 };
    uint32_t uniq[64]; int n_uniq = 0;

    fprintf(stderr, "[reg#] SWFRES tick=%lu engine=0x%08x swf_vptr=0x%08x\n",
            tick, engine, k_swf_vptr);
    if (mp_ok(engine, 0x180u)) {
        for (int idx = 0; idx < 4; ++idx) {
            const uint32_t data = MEM32(engine + d_off[idx]);
            const uint32_t raw = MEM32(engine + c_off[idx]);
            const uint32_t n = raw > 32u ? 32u : raw;
            fprintf(stderr,
                    "[reg#] SWFRES tick=%lu ARRAY kind=%s data=0x%08x n_raw=0x%08x n=%lu\n",
                    tick, kind[idx], data, raw, (unsigned long)n);
            if (!n || !mp_ok(data, (uint64_t)n * 4u)) continue;
            for (uint32_t i = 0u; i < n; ++i) {
                const uint32_t rec = MEM32(data + 4u * i);
                if (!mp_ok(rec, 4u)) continue;
                int seen = 0;
                for (int k = 0; k < n_uniq; ++k) if (uniq[k] == rec) { seen = 1; break; }
                if (!seen && n_uniq < 64) uniq[n_uniq++] = rec;
                char name[64]; name[0] = '\0';
                for (unsigned off = 0u; off < 0x40u; off += 4u) {
                    char decoded[64];
                    if (!reg_ascii_at(mp_ok(rec + off, 4u) ? MEM32(rec + off) : 0u,
                                      decoded, sizeof(decoded))) continue;
                    snprintf(name, sizeof(name), "%s", decoded);
                    for (int t = 0; t < 4; ++t) {
                        if (!mv_name_contains(decoded, target[t])) continue;
                        hit[t] = 1;
                        fprintf(stderr,
                                "[reg#] SWFRES tick=%lu NAME kind=%s i=%lu rec=0x%08x off=0x%02x name='%s' target=%s\n",
                                tick, kind[idx], (unsigned long)i, rec, off, decoded,
                                target_label[t]);
                    }
                    break;
                }
                if (name[0])
                    fprintf(stderr,
                            "[reg#] SWFRES tick=%lu ENTRY kind=%s i=%lu rec=0x%08x name='%s' rec0=0x%08x\n",
                            tick, kind[idx], (unsigned long)i, rec, name, MEM32(rec));
                else
                    fprintf(stderr,
                            "[reg#] SWFRES tick=%lu ENTRY kind=%s i=%lu rec=0x%08x name=UNRESOLVED rec0=0x%08x\n",
                            tick, kind[idx], (unsigned long)i, rec, MEM32(rec));
            }
        }
    }

    int defs = 0, defs_swf = 0;
    for (int i = 0; i < BS_MV_SWFS; ++i) {
        const uint32_t def = __atomic_load_n(&s_mv_swf_defs[i], __ATOMIC_RELAXED);
        if (!def) continue;
        ++defs;
        const uint32_t vt = mp_ok(def, 4u) ? MEM32(def) : 0u;
        if (vt == k_swf_vptr) ++defs_swf;
        fprintf(stderr,
                "[reg#] SWFRES tick=%lu DEF#%d ptr=0x%08x vptr=0x%08x is_swf=%d name='%s'\n",
                tick, i, def, vt, vt == k_swf_vptr, s_mv_swf_names[i]);
        for (int t = 0; t < 4; ++t)
            if (mv_name_contains(s_mv_swf_names[i], target[t])) hit[t] = 1;
    }

    int wrappers = 0, wrapper_defs_swf = 0;
    for (int i = 0; i < BS_MP_MAX_OBJS; ++i) {
        const uint32_t obj = __atomic_load_n(&s_mp_obj[i], __ATOMIC_RELAXED);
        if (!obj || !mp_ok(obj, 0x34u)) continue;
        ++wrappers;
        const uint32_t def = MEM32(obj + 0x30u);
        if (!def) continue;
        const uint32_t vt = mp_ok(def, 4u) ? MEM32(def) : 0u;
        if (vt != k_swf_vptr) continue;
        ++wrapper_defs_swf;
        fprintf(stderr,
                "[reg#] SWFRES tick=%lu OBJDEF obj=0x%08x def=0x%08x vptr=0x%08x is_swf=1\n",
                tick, obj, def, vt);
    }

    fprintf(stderr,
            "[reg#] SWFRES tick=%lu TOTALS array_records=%d tracked_defs=%d defs_swf=%d "
            "tracked_wrappers=%d wrapper_defs_swf=%d mainmenu=%d pressstart=%d cert=%d fonts=%d\n",
            tick, n_uniq, defs, defs_swf, wrappers, wrapper_defs_swf,
            hit[0], hit[1], hit[2], hit[3]);
    fflush(stderr);
}

/* ---- Task 4E: forced LoadSwfMovie calls (BS_FORCEMENU=<tick>) ---------------
 * Copies the argument layout of the game's own call site (x86_shard_356.c:
 * 2624-2644): [esp]=return sentinel, [esp+4]=engine, [esp+8]=char* name,
 * [esp+12]=0, ESI=wrapper. Names are written into guest arena memory, so no
 * host pointer ever crosses into the guest. Every candidate fires in one shot
 * at the same tick; ESP/regs are restored once at the end. */
static void sample_forcemenu_call(X86Cpu* cpu) {
    static __thread int s_in_fm = 0;
    static volatile int s_fired = 0;

    if (!s_fm || s_in_fm) return;
    if (g_bs_tick_count < s_fm_tick) return;
    if (__atomic_exchange_n(&s_fired, 1, __ATOMIC_ACQ_REL)) return;

    const uint32_t engine = __atomic_load_n(&s_fm_engine, __ATOMIC_RELAXED);
    const uint32_t wrapper = __atomic_load_n(&s_fm_wrapper, __ATOMIC_RELAXED);
    const int wrapper_ok = wrapper && mp_ok(wrapper, 0x38u);
    const uint32_t frame_esp = cpu->esp - 16u;
    if (frame_esp < 0x1000u || frame_esp > g_x86_arena.stack_top) {
        fprintf(stderr, "[fm#] skip tick=%lu th=0x%lx frame=0x%08x\n",
                (unsigned long)g_bs_tick_count, (unsigned long)pthread_self(), frame_esp);
        fflush(NULL);
        return;
    }

    const X86Cpu saved = *cpu;
    uint32_t winning_def = 0u;
    const char* winning_name = NULL;
    s_in_fm = 1;
    for (uint32_t cand = 0u; cand < (uint32_t)s_fm_n; ++cand) {
        const char* const name = s_fm_names[cand];
        const uint32_t name_len = (uint32_t)(strlen(name) + 1u);
        const uint32_t name_vma = bs_arena_alloc(name_len);
        if (!name_vma || (uint64_t)name_vma + name_len > (uint64_t)g_x86_arena.size) {
            fprintf(stderr, "[fm#] cand=%u name='%s' skip: no guest buffer\n",
                    cand + 1u, name);
            fflush(NULL);
            continue;
        }
        for (uint32_t i = 0u; i < name_len; ++i) MEM8(name_vma + i) = (uint8_t)name[i];
        MEM32(frame_esp)       = 0xdead0002u + cand; /* unique caller sentinel per candidate */
        MEM32(frame_esp + 4u)  = engine;             /* arg0: engine (LoadMovie arg1) */
        MEM32(frame_esp + 8u)  = name_vma;           /* arg1: caller-written char* name */
        MEM32(frame_esp + 12u) = 0u;                 /* arg2 */
        const uint32_t caller_written = MEM32(frame_esp + 8u);

        cpu->esp = frame_esp;
        cpu->eip = 0u;
        if (wrapper_ok) cpu->esi = wrapper;
        x86_call(cpu, 0x005c9c5cu);
        const uint32_t load_eax = cpu->eax;
        uint32_t def = load_eax;
        if (load_eax && wrapper_ok) {
            MEM32(wrapper + 0x30u) = load_eax; /* exact game sequence at 0x005ca408 */
            def = MEM32(wrapper + 0x30u);
        }
        fprintf(stderr,
                "[fm#] cand=%u name='%s' caller_written=0x%08x eax=0x%08x "
                "w30=0x%08x outcome=%s tick=%lu th=0x%lx\n",
                cand + 1u, name, caller_written, load_eax, def,
                def ? "def" : "null", (unsigned long)g_bs_tick_count,
                (unsigned long)pthread_self());
        fflush(NULL);

        if (def && wrapper_ok && !winning_def) {
            winning_def = def;
            winning_name = name;
            /* Immediate game lifecycle on the SAME wrapper; +0x30 def / +0x34 root stay attached. */
            MEM32(frame_esp)       = 0xdead0003u;
            MEM32(frame_esp + 4u)  = wrapper;
            MEM32(frame_esp + 8u)  = 0u;
            MEM32(frame_esp + 12u) = 0u;
            cpu->esp = frame_esp; cpu->eip = 0u;
            x86_call(cpu, 0x005d5e60u);
            const uint32_t init_eax = cpu->eax;
            cpu->esp = frame_esp; cpu->eip = 0u;
            x86_call(cpu, 0x005d6274u);
            const uint32_t start_eax = cpu->eax;
            fprintf(stderr,
                    "[fm#] ATTACH name='%s' MovieInit=0x005d5e60 eax=0x%08x "
                    "Start=0x005d6274 eax=0x%08x obj=0x%08x def=0x%08x root=0x%08x tick=%lu\n",
                    winning_name, init_eax, start_eax, wrapper, def,
                    mp_ok(wrapper, 0x38u) ? MEM32(wrapper + 0x34u) : 0u,
                    (unsigned long)g_bs_tick_count);
            fflush(NULL);
        }
    }
    if (winning_def && wrapper_ok) {
        MEM32(wrapper + 0x30u) = winning_def; /* later probes must not detach it */
    } else if (winning_def) {
        fprintf(stderr, "[fm#] ATTACH skipped: no captured wrapper\n");
        fflush(NULL);
    }
    s_in_fm = 0;
    *cpu = saved; /* transparent: restore guest ESP/regs/flags */
}

/* ---- Task 4U: Start(name) on the boot-created UGFxMoviePlayer -------------
 * Reuses the constructor-captured player (vt 0x01b00b98) and the validated
 * x86_call frame pattern: [esp]=unique sentinel, [esp+4]=this, [esp+8]=arg1,
 * [esp+12]=arg2, name NUL-terminated in the guest arena. Start's prologue
 * reads [ebp+8]=this and treats [ebp+0xc] as a truthy arg, so v1 uses the
 * LoadSwfMovie-shaped name pointer and v2 uses flag=1 with the name one slot
 * deeper. Two calls, one tick, one run; full CPU restore keeps it transparent.
 */
static void sample_startname_call(X86Cpu* cpu) {
    static __thread int s_in_st = 0;
    static volatile int s_fired = 0;

    if (!s_st_en || s_in_st) return;
    if (g_bs_tick_count < s_st_tick) return;
    if (__atomic_exchange_n(&s_fired, 1, __ATOMIC_ACQ_REL)) return;

    uint32_t player = 0u;
    for (int i = 0; i < BS_MN_MAX; ++i) {
        const uint32_t o = __atomic_load_n(&s_mn_plr_obj[i], __ATOMIC_RELAXED);
        if (!o || !mp_ok(o, 0x38u) || MEM32(o) != 0x01b00b98u) continue;
        if (MEM32(o + 0x30u) || MEM32(o + 0x34u)) continue;
        player = o; break;
    }
    const uint32_t frame_esp = cpu->esp - 16u;
    if (!player || frame_esp < 0x1000u || frame_esp > g_x86_arena.stack_top) {
        fprintf(stderr, "[st#] name='%s' argsetup=SKIP player=0x%08x frame=0x%08x tick=%lu th=0x%lx\n",
                s_st_name, player, frame_esp, (unsigned long)g_bs_tick_count,
                (unsigned long)pthread_self());
        fflush(NULL);
        return;
    }

    const uint32_t name_len = (uint32_t)strlen(s_st_name) + 1u;
    const uint32_t name_vma = bs_arena_alloc(name_len);
    if (!name_vma || (uint64_t)name_vma + name_len > (uint64_t)g_x86_arena.size) {
        fprintf(stderr, "[st#] name='%s' argsetup=SKIP_NO_ARENA tick=%lu\n",
                s_st_name, (unsigned long)g_bs_tick_count);
        fflush(NULL);
        return;
    }
    for (uint32_t i = 0u; i < name_len; ++i) MEM8(name_vma + i) = (uint8_t)s_st_name[i];

    const uint32_t engine = __atomic_load_n(&s_mp_engine, __ATOMIC_RELAXED);
    const int engine_ok = mp_ok(engine, 0x180u);
    const uint32_t before_cnt = engine_ok ? MEM32(engine + 0x128u) + MEM32(engine + 0x17cu) +
                                            MEM32(engine + 0x160u) + MEM32(engine + 0x164u) : 0u;
    const X86Cpu saved = *cpu;
    s_in_st = 1;
    for (int variant = 1; variant <= 2; ++variant) {
        const uint32_t arg1 = (variant == 1) ? name_vma : 1u;
        const uint32_t arg2 = (variant == 1) ? 0u : name_vma;
        *cpu = saved;
        MEM32(frame_esp)       = 0xdead0010u + (uint32_t)variant;
        MEM32(frame_esp + 4u)  = player;
        MEM32(frame_esp + 8u)  = arg1;
        MEM32(frame_esp + 12u) = arg2;
        cpu->esp = frame_esp;
        cpu->eip = 0u;
        x86_call(cpu, 0x005d6274u);

        const uint32_t eax = cpu->eax;
        const uint32_t w30 = mp_ok(player, 0x38u) ? MEM32(player + 0x30u) : 0u;
        const uint32_t w34 = mp_ok(player, 0x38u) ? MEM32(player + 0x34u) : 0u;
        fprintf(stderr,
                "[st#] name='%s' argsetup=v%d:this=0x%08x,arg1=0x%08x,arg2=0x%08x "
                "nameptr=0x%08x eax=0x%08x w30_after=0x%08x w34_after=0x%08x "
                "tick=%lu th=0x%lx\n",
                s_st_name, variant, player, arg1, arg2, name_vma, eax, w30, w34,
                (unsigned long)g_bs_tick_count, (unsigned long)pthread_self());
        fflush(NULL);

        if (w30) {
            const uint32_t after_cnt = engine_ok ? MEM32(engine + 0x128u) + MEM32(engine + 0x17cu) +
                                                   MEM32(engine + 0x160u) + MEM32(engine + 0x164u) : 0u;
            fprintf(stderr,
                    "[st#] NEW_DEF name='%s' variant=%d def=0x%08x arrays_grew=%d "
                    "counts=%u->%u tick=%lu\n",
                    s_st_name, variant, w30, after_cnt > before_cnt ? 1 : 0,
                    before_cnt, after_cnt, (unsigned long)g_bs_tick_count);
            fflush(NULL);
            reg_dump(engine);
        }
    }
    s_in_st = 0;
    *cpu = saved; /* transparent: restore guest ESP/regs/flags */
}

/* ---- Task 4M: rewrite a REAL LoadSwfMovie name pointer (BS_SWAPNAME) -----
 * At 0x005c9c5c entry [esp+8] is the guest char* name. If it names one of the
 * three known boot movies, point it at our own NUL-terminated string in the
 * guest arena and let the game call proceed with its own caller/this/regs.
 */
static void sample_swapname(X86Cpu* cpu, uint32_t target_vma) {
    if (target_vma != 0x005c9c5cu) return;
    if (__atomic_load_n(&s_swap_fired, __ATOMIC_RELAXED)) return;
    if (cpu->esp > g_x86_arena.stack_top ||
        (uint64_t)cpu->esp + 12u > (uint64_t)g_x86_arena.size) return;

    char orig[128];
    mv_decode_swf_name(MEM32(cpu->esp + 8u), orig, sizeof(orig));
    static const char* const known[3] = {
        "GFXScriptReferenced.CertUtilityScreen_Dec01_Data",
        "GFxFonts_INT.INTFonts_Data",
        "GFxMouseMovieInfos.XMouseCursor_Oct22"
    };
    int match = 0;
    for (int i = 0; i < 3; ++i)
        if (strcmp(orig, known[i]) == 0) { match = 1; break; }
    if (!match) return;
    if (__atomic_exchange_n(&s_swap_fired, 1, __ATOMIC_ACQ_REL)) return;

    const uint32_t len = (uint32_t)strlen(s_swap_to) + 1u;
    const uint32_t dest = bs_arena_alloc(len);
    if (!dest || (uint64_t)dest + len > (uint64_t)g_x86_arena.size) {
        fprintf(stderr, "[sw#] from=%s to=%s tick=%lu caller=0x%08x SKIP: no guest buffer\n",
                orig, s_swap_to, (unsigned long)g_bs_tick_count,
                cpu->esp <= g_x86_arena.stack_top ? MEM32(cpu->esp) : 0u);
        fflush(stderr);
        __atomic_store_n(&s_swap_fired, 0, __ATOMIC_RELEASE);
        return;
    }
    for (uint32_t i = 0u; i < len; ++i) MEM8(dest + i) = (uint8_t)s_swap_to[i];

    const uint32_t old_name = MEM32(cpu->esp + 8u);
    const uint32_t caller = MEM32(cpu->esp);
    MEM32(cpu->esp + 8u) = dest;
    fprintf(stderr, "[sw#] from=%s to=%s tick=%lu caller=0x%08x ptr=0x%08x->0x%08x\n",
            orig, s_swap_to, (unsigned long)g_bs_tick_count, caller, old_name, dest);
    fflush(stderr);
}

static void sample_menulife(X86Cpu* cpu, uint32_t target_vma) {
    if (!s_menupro) return;
    const uint32_t caller = cpu->esp <= g_x86_arena.stack_top ? MEM32(cpu->esp) : 0u;
    const uint32_t a0 = MEM32(cpu->esp + 4u), a1 = MEM32(cpu->esp + 8u);

    /* LoadSwfMovie's ONLY capture path is bs_mv_on_swf_return() in
     * src/recomp/thunk_bridge.c:3983, called at the exact guest return. No
     * caller-address fallback exists here (the earlier comment claiming one
     * was wrong and has been deleted). */
    /* LoadMovie return site: 0x005d5ecd stores EAX into player+0x28, then
     * 0x005d5ee0 calls the def's +0x1c virtual. At that x86_call entry the
     * guest EBX still holds the player. The name decoded at LoadMovie's
     * caller argument [esp+8] is logged as caller-name evidence ONLY; it does
     * NOT publish a menu def, because it is not the returned def's name. */
    if (caller == 0x005d5ee3u) {
        const uint32_t player = cpu->ebx;
        const uint32_t movie = mp_ok(player, 0x30u) ? MEM32(player + 0x28u) : 0u;
        uint32_t def = 0u, root = 0u, dlcnt = 0u, raw_c4 = 0u;
        int count_ok = 0;
        mv_read_fields(movie, &def, &root, &dlcnt, &count_ok, &raw_c4);
        /* Task 4A': the return value is the wrapper in player+0x28; its +0x30 is the def. */
        lr_on_lm_return(movie, def, (unsigned long)g_bs_tick_count);
        const uint32_t player_root = mp_ok(player, 0x38u) ? MEM32(player + 0x34u) : 0u;
        if (!root) root = player_root;
        if (!count_ok) count_ok = mv_display_count(root, &dlcnt, &raw_c4);
        mv_emit(BS_MV_INIT, player, def, root, dlcnt, count_ok, raw_c4,
                movie, s_mv_lm_name);
        mp_add_obj(movie);
    }

    switch (target_vma) {
    case 0x005ca20cu: __atomic_fetch_add(&g_at_ctor, 1u, __ATOMIC_RELAXED);
        mv_decode_swf_name(MEM32(cpu->esp + 8u), s_mv_lm_name,
                           sizeof(s_mv_lm_name));
        /* Task 4D: LoadMovie arg1 is the engine the game passes as LoadSwfMovie arg0. */
        if (s_fm && a1) __atomic_store_n(&s_fm_engine, a1, __ATOMIC_RELAXED);
        /* Task 4A': caller + requested name at the LoadMovie entry. */
        lr_begin(0u, caller, s_mv_lm_name);
        break;
    case 0x005c9c5cu:
        mv_decode_swf_name(MEM32(cpu->esp + 8u), s_mv_swf_name,
                           sizeof(s_mv_swf_name));
        s_mv_swf_wrapper = cpu->esi;
        /* Task 4D: the game's movie wrapper (ESI at this call site; +0x30 = def). */
        if (s_fm && cpu->esi) __atomic_store_n(&s_fm_wrapper, cpu->esi, __ATOMIC_RELAXED);
        /* Task 4A': caller + requested name at the LoadSwfMovie entry. */
        lr_begin(1u, caller, s_mv_swf_name);
        break;
    case 0x01404cc6u:   /* __cxa_throw: exception strings for a pending request */
        lr_on_throw(cpu);
        break;
    case 0x005c8e86u:
        __atomic_store_n(&s_mv_engine, a0, __ATOMIC_RELAXED); break;
    case 0x005da89cu: mv_emit_derived(BS_MV_CTOR, a0, target_vma); break;
    case 0x005d5e60u: __atomic_fetch_add(&g_at_calls, 1u, __ATOMIC_RELAXED); at_entry(cpu); mv_emit_derived(BS_MV_INIT, a0, target_vma); break;
    case 0x005d6274u: mv_emit_derived(BS_MV_START, a0, target_vma); break;
    case 0x005ca678u:
        /* Both the +0x124 and the nested +0x148+0x18*i insertions are real
         * movie-array writes; the helper's other callers are excluded. */
        if (a1 == a0 + 0x124u ||
            (a1 >= a0 + 0x148u && ((a1 - (a0 + 0x148u)) % 0x18u) == 0u)) {
            const uint32_t obj = mp_ok(a0, 0x5cu) ? MEM32(a0 + 0x58u) : 0u;
            mv_emit_derived(BS_MV_ATTACH, obj, a1);
            mv_engine_arrays(a0, "insert-124-148");
        }
        break;
    case 0x005ca6feu:
        mv_emit_derived(BS_MV_ATTACH, a1, a0);
        mv_engine_arrays(a0, "insert-178");
        break;
    case 0x005d6a2eu:  /* real Advance */
    case 0x005da896u:  /* empty +0xe8 stub */
        mv_emit_derived(BS_MV_ADVANCE, a0, target_vma); break;
    case 0x0072b2e2u: mv_emit_derived(BS_MV_DRAW, a0, target_vma); break;
    default: break;
    }
    mv_second_sample();
}

/* ---- Task 1 BS_PEPROBE: UnrealScript execution census ----------------------
 * The bytecode dispatch loop is INLINED in ProcessInternal 0x0080d1f0: at
 * 0x0080d2d9 it reads FFrame+0x18 (Code), advances past each opcode and calls
 * the native selected from the runtime tables 0x01c102e0/e4 (0x0080d313 and
 * 0x0080d356). There is no single x86_call target for that loop, so the census
 * counts entries into its enclosing function 0x0080d1f0 (called by
 * 0x00815962/0x00816f68, both themselves opcode dispatchers). FFrame::Step
 * 0x00816928 is only a native helper: it executes the same table dispatch and
 * calls FFrame::GetStackTrace on failure, but was entered 3x/12 s, so it is
 * NOT a proxy for overall script execution. BS_PE_ADDR=0x... selects either
 * address without a rebuild. The first 32 distinct caller/target pairs are
 * logged on first sight and again with final counts at SIGALRM, followed by
 * [pe#] TOTAL. Unset env emits nothing; enabled with zero hits still emits
 * [pe#] TOTAL=0 because the handler is installed at knob-read time.
 *
 * Pair-map concurrency: insertion is serialised by s_pe_pair_mutex (cold path,
 * at most 32 slots). A slot is filled with target+count first and only then
 * PUBLISHED by a release store to its caller; the signal handler uses an
 * acquire load of caller and never locks, so it cannot observe a half-filled
 * slot and two threads cannot claim two slots for the same pair. */
enum { BS_PE_PAIRS = 32 };
static volatile uint32_t s_pe_callers[BS_PE_PAIRS], s_pe_pair_targets[BS_PE_PAIRS];
static volatile unsigned long long s_pe_pair_counts[BS_PE_PAIRS];
static volatile unsigned long long s_pe_total = 0ull;
static volatile int s_pe_distinct = 0, s_pe_alarm_checked = 0;
static struct sigaction s_pe_prev_alarm;

static void bs_pe_alarm(int sig, siginfo_t* info, void* ctx) {
    char buf[512]; char* p = buf;
    for (int i = 0; i < BS_PE_PAIRS; ++i) {
        /* Acquire pairs with the release publication of caller below. */
        const uint32_t caller = __atomic_load_n(&s_pe_callers[i], __ATOMIC_ACQUIRE);
        const unsigned long long n =
            __atomic_load_n(&s_pe_pair_counts[i], __ATOMIC_RELAXED);
        if (!caller || !n) continue;
        p = bs_dlistpop_str(p, "[pe#] n=");
        p = bs_dlistpop_u64(p, n);
        p = bs_dlistpop_str(p, " caller=");
        p = bs_dlistpop_hex32(p, caller);
        p = bs_dlistpop_str(p, " target=");
        p = bs_dlistpop_hex32(p,
            __atomic_load_n(&s_pe_pair_targets[i], __ATOMIC_RELAXED));
        *p++ = '\n';
        (void)!write(2, buf, (size_t)(p - buf));
        p = buf;
    }
    p = bs_dlistpop_str(p, "[pe#] TOTAL=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_pe_total, __ATOMIC_RELAXED));
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
    if (s_pe_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_pe_prev_alarm.sa_sigaction) { s_pe_prev_alarm.sa_sigaction(sig, info, ctx); return; }
    } else if (s_pe_prev_alarm.sa_handler == SIG_IGN) return;
    _exit(128 + sig);
}
static void bs_pe_install_alarm(void) {
    struct sigaction cur;
    if (sigaction(SIGALRM, NULL, &cur) == 0 &&
        (cur.sa_flags & SA_SIGINFO) && cur.sa_sigaction == bs_pe_alarm) return;
    struct sigaction sa; memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_pe_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_pe_prev_alarm);
}
/* The runner's main() installs its own SIGALRM handler after constructors, so
 * re-check once on the first guest call when the knob is enabled. */
static void bs_pe_ensure_alarm(void) {
    if (!__atomic_exchange_n(&s_pe_alarm_checked, 1, __ATOMIC_ACQ_REL))
        bs_pe_install_alarm();
}
static void pe_note_pair(uint32_t caller, uint32_t target) {
    for (int i = 0; i < BS_PE_PAIRS; ++i) {
        if (__atomic_load_n(&s_pe_callers[i], __ATOMIC_ACQUIRE) == caller &&
            __atomic_load_n(&s_pe_pair_targets[i], __ATOMIC_RELAXED) == target) {
            __atomic_fetch_add(&s_pe_pair_counts[i], 1ull, __ATOMIC_RELAXED);
            return;
        }
    }
    if (__atomic_load_n(&s_pe_distinct, __ATOMIC_RELAXED) >= BS_PE_PAIRS) return;
    pthread_mutex_lock(&s_pe_pair_mutex);
    for (int i = 0; i < BS_PE_PAIRS; ++i) {
        if (__atomic_load_n(&s_pe_callers[i], __ATOMIC_RELAXED) == caller &&
            __atomic_load_n(&s_pe_pair_targets[i], __ATOMIC_RELAXED) == target) {
            __atomic_fetch_add(&s_pe_pair_counts[i], 1ull, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&s_pe_pair_mutex);
            return;
        }
    }
    for (int i = 0; i < BS_PE_PAIRS; ++i) {
        if (__atomic_load_n(&s_pe_callers[i], __ATOMIC_RELAXED) != 0u) continue;
        __atomic_store_n(&s_pe_pair_targets[i], target, __ATOMIC_RELAXED);
        __atomic_store_n(&s_pe_pair_counts[i], 1ull, __ATOMIC_RELAXED);
        /* Publish last: a reader that sees caller also sees target/count. */
        __atomic_store_n(&s_pe_callers[i], caller, __ATOMIC_RELEASE);
        __atomic_fetch_add(&s_pe_distinct, 1, __ATOMIC_RELAXED);
        fprintf(stderr, "[pe#] n=1 caller=0x%08x target=0x%08x\n", caller, target);
        fflush(stderr);
        break;
    }
    pthread_mutex_unlock(&s_pe_pair_mutex);
}
static void sample_pe(X86Cpu* cpu, uint32_t target_vma) {
    if (target_vma != __atomic_load_n(&s_pe_target, __ATOMIC_RELAXED)) return;
    const uint32_t caller = cpu->esp <= g_x86_arena.stack_top ? MEM32(cpu->esp) : 0u;
    __atomic_fetch_add(&s_pe_total, 1ull, __ATOMIC_RELAXED);
    /* 0 is the "empty slot" sentinel; count the hit but never create a pair. */
    if (!caller) return;
    pe_note_pair(caller, target_vma);
}

/* Task 4x: fire one Return key through the two plausible Carbon keyboard specs
 * at one tick. The helper owns the event table and logs [ki#] before dispatch. */
static void sample_keyinject(X86Cpu* cpu, uint32_t target_vma) {
    (void)cpu;
    if (!s_keyinject_on || target_vma != 0x0067e7a6u) return;
    if (g_bs_tick_count < s_keyinject_tick) return;
    static volatile int s_fired = 0;
    if (__atomic_exchange_n(&s_fired, 1, __ATOMIC_ACQ_REL)) return;
    static const uint32_t variants[2][2] = {
        { 0x6b657962u, 1u }, /* 'keyb', kEventRawKeyDown  */
        { 0x6b657920u, 1u }  /* 'key ', kEventKeyDown     */
    };
    fprintf(stderr, "[ki#] fire tick=%llu code=0x%02x variants=%u\n",
            (unsigned long long)g_bs_tick_count, 0x24u, 2u);
    fflush(stderr);
    for (unsigned i = 0; i < 2u; i++)
        bs_keyinject_fire(variants[i][0], variants[i][1], 0x24u /* Return */);
}

/* ---- BS_FPS=1: wall-clock frame-rate telemetry -------------------------------------
 * The swap is thunk_bridge's "flushBuffer" branch of _objc_msgSend (0x01404b70).
 * This hook stamps that call with CLOCK_MONOTONIC; every frame delta comes from
 * consecutive stamps, never from a guest tick counter or a periodic sampler.
 * Fixed 4096-entry ms ring for the run, 1024 for the current wall-clock second,
 * 256 per-second fps samples for the TOTAL percentiles. No allocation, no library.
 * Unset gate: no hook call, no signal handler, no output.
 */
enum { BS_FPS_RING = 4096, BS_FPS_IV_RING = 1024, BS_FPS_RATES = 256 };

static volatile uint64_t s_fps_delta_us[BS_FPS_RING];
static volatile unsigned s_fps_ring_head = 0u, s_fps_ring_n = 0u;
static volatile uint64_t s_fps_iv_delta_us[BS_FPS_IV_RING];
static volatile unsigned s_fps_iv_head = 0u, s_fps_iv_n = 0u;
static volatile double s_fps_rates[BS_FPS_RATES];
static volatile unsigned s_fps_rates_n = 0u;
static volatile uint64_t s_fps_start_ns = 0ull, s_fps_prev_ns = 0ull;
static volatile uint64_t s_fps_report_ns = 0ull, s_fps_next_ns = 0ull;
static volatile unsigned long long s_fps_swaps = 0ull, s_fps_iv_swaps = 0ull;
static volatile int s_fps_alarm_checked = 0;
static struct sigaction s_fps_prev_alarm;

static uint64_t bs_fps_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void bs_fps_push(volatile uint64_t* ring, unsigned cap,
                        volatile unsigned* head, volatile unsigned* n, uint64_t us) {
    const unsigned h = __atomic_load_n(head, __ATOMIC_RELAXED);
    ring[h] = us;
    __atomic_store_n(head, (h + 1u) % cap, __ATOMIC_RELEASE);
    if (__atomic_load_n(n, __ATOMIC_RELAXED) < cap)
        __atomic_fetch_add(n, 1u, __ATOMIC_ACQ_REL);
}

/* In-place heapsort: async-signal-safe (the TOTAL line is emitted from SIGALRM). */
static void bs_fps_sift(double* a, unsigned root, unsigned end) {
    for (;;) {
        unsigned child = root * 2u + 1u;
        if (child >= end) return;
        if (child + 1u < end && a[child + 1u] > a[child]) ++child;
        if (a[root] >= a[child]) return;
        const double t = a[root]; a[root] = a[child]; a[child] = t;
        root = child;
    }
}
static void bs_fps_sort(double* a, unsigned n) {
    for (unsigned i = n / 2u; i > 0u; --i) bs_fps_sift(a, i - 1u, n);
    for (unsigned end = n; end > 1u; ) {
        --end;
        const double t = a[0]; a[0] = a[end]; a[end] = t;
        bs_fps_sift(a, 0u, end);
    }
}
static double bs_fps_ring_pct(volatile uint64_t* ring, unsigned n, unsigned cap,
                              unsigned pct) {
    double tmp[BS_FPS_RING];
    unsigned i, idx;
    if (!n) return 0.0;
    if (n > cap) n = cap;
    for (i = 0u; i < n; ++i)
        tmp[i] = (double)__atomic_load_n(&ring[i], __ATOMIC_RELAXED) / 1000.0;
    bs_fps_sort(tmp, n);
    idx = (unsigned)((unsigned long long)n * pct / 100ull);
    if (idx >= n) idx = n - 1u;
    return tmp[idx];
}
static double bs_fps_rate_pct(unsigned pct) {
    double tmp[BS_FPS_RATES];
    unsigned i, idx;
    const unsigned n = __atomic_load_n(&s_fps_rates_n, __ATOMIC_ACQUIRE);
    if (!n) return 0.0;
    /* Slots are written once before the release store to s_fps_rates_n. */
    for (i = 0u; i < n; ++i) tmp[i] = s_fps_rates[i];
    bs_fps_sort(tmp, n);
    idx = (unsigned)((unsigned long long)n * pct / 100ull);
    if (idx >= n) idx = n - 1u;
    return tmp[idx];
}

/* Signal-safe fixed 3-decimal formatter (no snprintf in the SIGALRM path). */
static char* bs_fps_fmt3(char* p, double v) {
    unsigned long long scaled;
    unsigned frac;
    if (v < 0.0) v = 0.0;
    if (v > 1000000.0) v = 1000000.0;
    scaled = (unsigned long long)(v * 1000.0 + 0.5);
    p = bs_dlistpop_u64(p, scaled / 1000ull);
    frac = (unsigned)(scaled % 1000ull);
    *p++ = '.';
    *p++ = (char)('0' + frac / 100u);
    *p++ = (char)('0' + (frac / 10u) % 10u);
    *p++ = (char)('0' + frac % 10u);
    return p;
}

static void bs_fps_alarm(int sig, siginfo_t* info, void* ctx) {
    char buf[512]; char* p = buf;
    const uint64_t now = bs_fps_now_ns();
    const double wall = s_fps_start_ns ?
        (double)(now - s_fps_start_ns) / 1000000000.0 : 0.0;
    const unsigned long long swaps = __atomic_load_n(&s_fps_swaps, __ATOMIC_RELAXED);
    const double avg = wall > 0.0 ? (double)swaps / wall : 0.0;
    const unsigned fn = __atomic_load_n(&s_fps_ring_n, __ATOMIC_RELAXED);
    const double fps50 = bs_fps_rate_pct(50u), fps05 = bs_fps_rate_pct(5u);
    const double ms50 = bs_fps_ring_pct(s_fps_delta_us, fn, BS_FPS_RING, 50u);
    const double msmax = bs_fps_ring_pct(s_fps_delta_us, fn, BS_FPS_RING, 100u);
    p = bs_dlistpop_str(p, "[fps#] TOTAL wall_s=");
    p = bs_fps_fmt3(p, wall);
    p = bs_dlistpop_str(p, " swaps=");
    p = bs_dlistpop_u64(p, swaps);
    p = bs_dlistpop_str(p, " fps_avg=");
    p = bs_fps_fmt3(p, avg);
    p = bs_dlistpop_str(p, " fps_p50=");
    p = bs_fps_fmt3(p, fps50);
    p = bs_dlistpop_str(p, " fps_p05=");
    p = bs_fps_fmt3(p, fps05);
    p = bs_dlistpop_str(p, " frame_ms_p50=");
    p = bs_fps_fmt3(p, ms50);
    p = bs_dlistpop_str(p, " frame_ms_max=");
    p = bs_fps_fmt3(p, msmax);
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
    /* Chain to the runner's SIGALRM dumper; it ends the process on X86_ALARM. */
    /* Task 2: the chain verdict rides the same end-of-run signal. Emitted here, after
     * this handler's own lines, so it always sees the whole run. */
    if (s_ch_on && !s_ch_verdict_done) { s_ch_verdict_done = 1; ch_verdict(); }
    eh_emit_model();
    if (s_fps_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_fps_prev_alarm.sa_sigaction) {
            s_fps_prev_alarm.sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (s_fps_prev_alarm.sa_handler == SIG_IGN) return;
    _exit(128 + sig);
}
static void bs_fps_install_alarm(void) {
    struct sigaction cur;
    if (sigaction(SIGALRM, NULL, &cur) == 0 &&
        (cur.sa_flags & SA_SIGINFO) && cur.sa_sigaction == bs_fps_alarm) return;
    struct sigaction sa; memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_fps_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_fps_prev_alarm);
}

/* Task 5: per-frame attribution of a slow swap. Reuses the EXISTING 1/64 guest
 * call histogram in recomp_runtime.c: bs_guest_hist_top gives a cumulative
 * snapshot, and the delta between consecutive swap snapshots is the frame's
 * sample set - no second sampler. Side-channel tallies are counted in
 * bs_diag_on_call (BS_FPS only) and cleared at every swap.
 * ponytail: fixed 4096-slot hash + top-10 insertion sort, built only on a slow
 * frame; replace with a streaming top-k if slow frames ever become frequent.
 */
extern int bs_guest_hist_top(uint32_t* vmas, uint32_t* counts, int n);
enum { BS_SLOWF_SLOTS = 4096, BS_SLOWF_TOP = 10 };
static uint32_t s_slowf_prev_vma[BS_SLOWF_SLOTS], s_slowf_prev_n[BS_SLOWF_SLOTS];
static uint32_t s_slowf_cur_vma[BS_SLOWF_SLOTS], s_slowf_cur_n[BS_SLOWF_SLOTS];
static uint32_t s_slowf_hash_vma[BS_SLOWF_SLOTS], s_slowf_hash_n[BS_SLOWF_SLOTS];
static volatile unsigned long long s_slowf_fs_miss, s_slowf_fs_open;
static volatile unsigned long long s_slowf_arena_big_bytes, s_slowf_arena_allocs;
static volatile unsigned long long s_slowf_cxa_throw, s_slowf_loader, s_slowf_draws;
static unsigned long long s_slowf_reports = 0ull;
static int s_slowf_cur_entries = 0;

static uint32_t bs_slowf_hash_slot(uint32_t vma) {
    return (vma * 2654435761u) >> 20;
}
static uint32_t bs_slowf_hash_get(uint32_t vma) {
    const uint32_t start = bs_slowf_hash_slot(vma);
    for (unsigned p = 0u; p < BS_SLOWF_SLOTS; ++p) {
        const uint32_t s = (start + p) & (BS_SLOWF_SLOTS - 1u);
        if (s_slowf_hash_vma[s] == vma) return s_slowf_hash_n[s];
        if (!s_slowf_hash_vma[s]) return 0u;
    }
    return 0u;
}
static void bs_slowf_hash_put(uint32_t vma, uint32_t n) {
    const uint32_t start = bs_slowf_hash_slot(vma);
    for (unsigned p = 0u; p < BS_SLOWF_SLOTS; ++p) {
        const uint32_t s = (start + p) & (BS_SLOWF_SLOTS - 1u);
        if (s_slowf_hash_vma[s] == vma || !s_slowf_hash_vma[s]) {
            s_slowf_hash_vma[s] = vma; s_slowf_hash_n[s] = n; return;
        }
    }
}
static void bs_slowf_top_add(uint32_t vma, uint32_t n,
                              uint32_t* top_v, uint32_t* top_n) {
    int pos = 0;
    while (pos < BS_SLOWF_TOP && top_n[pos] >= n) ++pos;
    if (pos >= BS_SLOWF_TOP) return;
    for (int i = BS_SLOWF_TOP - 1; i > pos; --i) {
        top_v[i] = top_v[i - 1]; top_n[i] = top_n[i - 1];
    }
    top_v[pos] = vma; top_n[pos] = n;
}
static void bs_slowf_emit(unsigned long long idx, double ms) {
    uint32_t top_v[BS_SLOWF_TOP] = {0}, top_n[BS_SLOWF_TOP] = {0};
    unsigned long long sampled = 0ull;
    memset(s_slowf_hash_vma, 0, sizeof(s_slowf_hash_vma));
    for (int i = 0; i < s_slowf_cur_entries; ++i)
        bs_slowf_hash_put(s_slowf_prev_vma[i], s_slowf_prev_n[i]);
    for (int i = 0; i < s_slowf_cur_entries; ++i) {
        const uint32_t v = s_slowf_cur_vma[i], n = s_slowf_cur_n[i];
        const uint32_t old = bs_slowf_hash_get(v);
        const uint32_t delta = n > old ? n - old : 0u;
        sampled += delta;
        bs_slowf_hash_put(v, n);
        bs_slowf_top_add(v, delta, top_v, top_n);
    }
    fprintf(stderr, "[slowf#%llu] idx=%llu ms=%.3f tick=%lu guest=",
            s_slowf_reports + 1ull, idx, ms, (unsigned long)g_bs_tick_count);
    for (int i = 0; i < BS_SLOWF_TOP; ++i)
        fprintf(stderr, "%s0x%08x:%u", i ? "," : "", top_v[i], top_n[i]);
    fprintf(stderr, " (top 10) fs_miss=%llu fs_open=%llu arena_big_bytes=%llu "
                    "arena_allocs=%llu cxa_throw=%llu loader=%llu gl_swap_draws=%llu "
                    "guest_sampled=%llu\n",
            __atomic_load_n(&s_slowf_fs_miss, __ATOMIC_RELAXED),
            __atomic_load_n(&s_slowf_fs_open, __ATOMIC_RELAXED),
            __atomic_load_n(&s_slowf_arena_big_bytes, __ATOMIC_RELAXED),
            __atomic_load_n(&s_slowf_arena_allocs, __ATOMIC_RELAXED),
            __atomic_load_n(&s_slowf_cxa_throw, __ATOMIC_RELAXED),
            __atomic_load_n(&s_slowf_loader, __ATOMIC_RELAXED),
            __atomic_load_n(&s_slowf_draws, __ATOMIC_RELAXED), sampled);
    fflush(stderr);
    ++s_slowf_reports;
}
static void bs_slowf_sample_hist(void) {
    s_slowf_cur_entries =
        bs_guest_hist_top(s_slowf_cur_vma, s_slowf_cur_n, BS_SLOWF_SLOTS);
}
static void bs_slowf_advance_hist(void) {
    memcpy(s_slowf_prev_vma, s_slowf_cur_vma, sizeof(s_slowf_prev_vma));
    memcpy(s_slowf_prev_n, s_slowf_cur_n, sizeof(s_slowf_prev_n));
}
static void bs_slowf_reset(void) {
    __atomic_store_n(&s_slowf_fs_miss, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&s_slowf_fs_open, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&s_slowf_arena_big_bytes, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&s_slowf_arena_allocs, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&s_slowf_cxa_throw, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&s_slowf_loader, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&s_slowf_draws, 0ull, __ATOMIC_RELAXED);
}
static void bs_slowf_note_call(X86Cpu* cpu, uint32_t target_vma) {
    switch (target_vma) {
    case 0x013ef8e8u: /* FSPathMakeRef: cache-independent miss-probe volume */
        __atomic_fetch_add(&s_slowf_fs_miss, 1ull, __ATOMIC_RELAXED); break;
    case 0x013ef8dcu: /* FSOpenFork */
        __atomic_fetch_add(&s_slowf_fs_open, 1ull, __ATOMIC_RELAXED); break;
    case 0x01404cc6u: /* __cxa_throw */
        __atomic_fetch_add(&s_slowf_cxa_throw, 1ull, __ATOMIC_RELAXED); break;
    case 0x0082c5f2u: /* ULinkerLoad::CreateLoader */
        __atomic_fetch_add(&s_slowf_loader, 1ull, __ATOMIC_RELAXED); break;
    case 0x013f0248u: { /* _malloc -> bs_arena_alloc */
        const uint32_t bytes = MEM32(cpu->esp + 4u);
        __atomic_fetch_add(&s_slowf_arena_allocs, 1ull, __ATOMIC_RELAXED);
        if (bytes > (4u << 20))
            __atomic_fetch_add(&s_slowf_arena_big_bytes, (unsigned long long)bytes,
                               __ATOMIC_RELAXED);
        break;
    }
    case 0x013efceau: case 0x013efcf0u: /* glDrawArrays, glDrawArraysInstancedARB */
    case 0x013efd08u: case 0x013efd0eu: case 0x013efd14u:
    case 0x013efd1au: case 0x013efd20u: /* all glDrawElements* / glDrawRangeElements* */
        __atomic_fetch_add(&s_slowf_draws, 1ull, __ATOMIC_RELAXED); break;
    default: break;
    }
}

static void bs_fps_note_swap(uint64_t now) {
    if (!s_fps_start_ns) {
        __atomic_store_n(&s_fps_start_ns, now, __ATOMIC_RELEASE);
        __atomic_store_n(&s_fps_report_ns, now, __ATOMIC_RELAXED);
        __atomic_store_n(&s_fps_next_ns, now + 1000000000ull, __ATOMIC_RELAXED);
    }
    const unsigned long long swaps =
        __atomic_fetch_add(&s_fps_swaps, 1ull, __ATOMIC_RELAXED) + 1ull;
    __atomic_fetch_add(&s_fps_iv_swaps, 1ull, __ATOMIC_RELAXED);
    const uint64_t prev = __atomic_exchange_n(&s_fps_prev_ns, now, __ATOMIC_ACQ_REL);
    bs_slowf_sample_hist();  /* snapshot the cumulative 1/64 histogram at this swap */
    if (prev && now > prev) {
        const uint64_t us = (now - prev) / 1000ull;
        if (us && us < 60000000ull) {
            bs_fps_push(s_fps_delta_us, BS_FPS_RING,
                        &s_fps_ring_head, &s_fps_ring_n, us);
            bs_fps_push(s_fps_iv_delta_us, BS_FPS_IV_RING,
                        &s_fps_iv_head, &s_fps_iv_n, us);
        }
        if ((double)us >= s_slowf_threshold_ms * 1000.0)
            bs_slowf_emit(swaps, (double)us / 1000.0);
    }
    bs_slowf_advance_hist();
    bs_slowf_reset();
    if (now >= __atomic_load_n(&s_fps_next_ns, __ATOMIC_RELAXED)) {
        const uint64_t report_ns = __atomic_load_n(&s_fps_report_ns, __ATOMIC_RELAXED);
        const double interval_s = (double)(now - report_ns) / 1000000000.0;
        const unsigned long long iv =
            __atomic_exchange_n(&s_fps_iv_swaps, 0ull, __ATOMIC_ACQ_REL);
        const unsigned ivn = __atomic_exchange_n(&s_fps_iv_n, 0u, __ATOMIC_ACQ_REL);
        __atomic_store_n(&s_fps_iv_head, 0u, __ATOMIC_RELAXED);
        const double p50 = bs_fps_ring_pct(s_fps_iv_delta_us, ivn, BS_FPS_IV_RING, 50u);
        const double p95 = bs_fps_ring_pct(s_fps_iv_delta_us, ivn, BS_FPS_IV_RING, 95u);
        const double pmax = bs_fps_ring_pct(s_fps_iv_delta_us, ivn, BS_FPS_IV_RING, 100u);
        fprintf(stderr,
                "[fps#] wall_s=%.3f swaps=%llu interval_s=%.3f "
                "frame_ms_p50=%.3f frame_ms_p95=%.3f frame_ms_max=%.3f\n",
                (double)(now - s_fps_start_ns) / 1000000000.0, swaps, interval_s,
                p50, p95, pmax);
        fflush(stderr);
        const unsigned r = __atomic_load_n(&s_fps_rates_n, __ATOMIC_RELAXED);
        if (r < BS_FPS_RATES && interval_s > 0.0) {
            s_fps_rates[r] = (double)iv / interval_s;
            __atomic_store_n(&s_fps_rates_n, r + 1u, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&s_fps_report_ns, now, __ATOMIC_RELAXED);
        __atomic_store_n(&s_fps_next_ns, now + 1000000000ull, __ATOMIC_RELAXED);
    }
}

static void sample_fps(X86Cpu* cpu, uint32_t target_vma) {
    if (!__atomic_load_n(&s_fps_alarm_checked, __ATOMIC_ACQUIRE)) {
        if (!__atomic_exchange_n(&s_fps_alarm_checked, 1, __ATOMIC_ACQ_REL))
            bs_fps_install_alarm();
    }
    bs_slowf_note_call(cpu, target_vma);  /* BS_FPS-only per-frame side channels */
    if (target_vma != 0x01404b70u) return;               /* _objc_msgSend */
    if (cpu->esp > g_x86_arena.stack_top ||
        (uint64_t)cpu->esp + 12u > (uint64_t)g_x86_arena.size) return;
    const uint32_t sel_vma = MEM32(cpu->esp + 8u);       /* arg1: SEL */
    if (!sel_vma || sel_vma >= g_x86_arena.size) return;
    const char* sel = (const char*)bs_arena_ptr(sel_vma);
    if (!sel || strcmp(sel, "flushBuffer") != 0) return;
    bs_fps_note_swap(bs_fps_now_ns());
}

/* BS_LOADUI=1: census of the four IMPLEMENTED UXGameViewportClient loading-screen
 * slots, the loading-movie INSTALL slot (the function containing the only real
 * store to [viewport+0x13c]), a per-60-guest-tick dump of the live viewport
 * fields, and a movie-event/field window at guest ticks 150-220. Unset = inert.
 * ponytail: five counters, first 8 calls each, fixed-width field lines; no framework. */
enum { BS_LOADUI_SLOTS = 5, BS_LOADUI_LOG = 8 };
static const uint32_t s_loadui_addr[BS_LOADUI_SLOTS] = {
    0x0137f7dcu, /* 68 CloseLoadingScreen */
    0x0137f83au, /* 67 BeginTestingConditionsForClosingLoadingScreen */
    0x0137f9d0u, /* 69 IsLoadingMovieShowing */
    0x0137f24eu, /* 70 IsTransitioningToLoadFromMainMenu */
    0x0137eb28u  /* install fn: store [edi+0x13c]=new movie at 0x0137ec6d */
};
static const char* const s_loadui_name[BS_LOADUI_SLOTS] = {
    "close", "begin_test", "is_showing", "is_transition", "install"
};

/* Tick-window movie events. The [mv#] labels mirror the BS_MENUPROBE lifecycle
 * but ride BS_LOADUI, so the black-frame window is logged in the SAME run as the
 * install counter. Every entry is a guest function entry observed by x86_call. */
enum { BS_LOADUI_WIN_SLOTS = 10 };
static const uint32_t s_loadui_win_addr[BS_LOADUI_WIN_SLOTS] = {
    0x005d6274u, /* start: UGFxMoviePlayer::Start */
    0x005d6a2eu, /* advance: real UGFxMoviePlayer::Advance */
    0x005da896u, /* advance_stub: empty +0xe8 virtual */
    0x0072b2e2u, /* draw: Scaleform movie Draw gate */
    0x012edee6u, /* onclose: UGFxMoviePlayer::OnClose */
    0x012eb79eu, /* ux_onclose: UXGFXMovie::OnClose */
    0x012edbf0u, /* dtor_player: UGFxMoviePlayer::~UGFxMoviePlayer */
    0x012edd8eu, /* dtor_uxmovie: UXGFXMovie::~UXGFXMovie */
    0x005d5c40u, /* close_v94: vtable +0x94 candidate teardown */
    0x005d6226u  /* close_v7c: vtable +0x7c candidate teardown */
};
static const char* const s_loadui_win_name[BS_LOADUI_WIN_SLOTS] = {
    "start", "advance", "advance_stub", "draw", "onclose", "ux_onclose",
    "dtor_player", "dtor_uxmovie", "close_v94", "close_v7c"
};
static volatile unsigned long long s_loadui_win_last_tick = 0ull;
static volatile unsigned long long s_loadui_n[BS_LOADUI_SLOTS];
static volatile uint64_t s_loadui_first_tick = 0ull, s_loadui_last_tick = 0ull;
static volatile uint32_t s_loadui_vp = 0u;
static volatile unsigned long long s_loadui_bucket = 0ull;
static volatile int s_loadui_alarm_checked = 0;
static struct sigaction s_loadui_prev_alarm;

static void bs_loadui_alarm(int sig, siginfo_t* info, void* ctx) {
    char buf[256]; char* p = buf;
    p = bs_dlistpop_str(p, "[loadui#] SUMMARY close=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_loadui_n[0], __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " begin_test=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_loadui_n[1], __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " is_showing=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_loadui_n[2], __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " is_transition=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_loadui_n[3], __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " install=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_loadui_n[4], __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " first_tick=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_loadui_first_tick, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " last_tick=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_loadui_last_tick, __ATOMIC_RELAXED));
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
    if (s_loadui_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_loadui_prev_alarm.sa_sigaction) {
            s_loadui_prev_alarm.sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (s_loadui_prev_alarm.sa_handler == SIG_IGN) return;
    _exit(128 + sig);
}

static void bs_loadui_install_alarm(void) {
    if (!__atomic_exchange_n(&s_loadui_alarm_checked, 1, __ATOMIC_ACQ_REL)) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = bs_loadui_alarm;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGALRM, &sa, &s_loadui_prev_alarm);
    }
}

static int bs_loadui_valid(uint32_t vp) {
    return vp >= 0x01000000u &&
           (uint64_t)vp + 0x364u <= (uint64_t)g_x86_arena.size;
}

static void bs_loadui_fields(uint32_t vp, unsigned long long tick) {
    if (!bs_loadui_valid(vp)) return;
    fprintf(stderr,
            "[loadui#] FIELDS tick=%llu vp=0x%08x f12c=0x%02x w12c=0x%08x "
            "f13c=0x%08x f140=0x%08x f144=0x%08x f148=0x%08x "
            "f360=0x%08x f360d=%u\n",
            tick, vp, (unsigned)MEM8(vp + 0x12cu), (unsigned)MEM32(vp + 0x12cu),
            (unsigned)MEM32(vp + 0x13cu), (unsigned)MEM32(vp + 0x140u),
            (unsigned)MEM32(vp + 0x144u), (unsigned)MEM32(vp + 0x148u),
            (unsigned)MEM32(vp + 0x360u), (unsigned)MEM32(vp + 0x360u));
    fflush(stderr);
}

/* Window logger: guest ticks 150-220 only. One field line per tick plus one
 * [mv#] line for each watched movie/teardown call, always carrying the live
 * viewport fields. No state is touched outside the window. */
static void bs_loadui_window(unsigned long long tick, uint32_t vp,
                             uint32_t target_vma, uint32_t this_vma) {
    if (tick < 150ull || tick > 220ull) return;
    unsigned long long last = __atomic_load_n(&s_loadui_win_last_tick, __ATOMIC_RELAXED);
    if (tick != last &&
        __atomic_compare_exchange_n(&s_loadui_win_last_tick, &last, tick, 0,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        if (bs_loadui_valid(vp))
            fprintf(stderr,
                    "[loadui#] WIN tick=%llu vp=0x%08x f13c=0x%08x f140=0x%08x "
                    "f144=0x%08x f12c=0x%02x\n",
                    tick, vp, (unsigned)MEM32(vp + 0x13cu), (unsigned)MEM32(vp + 0x140u),
                    (unsigned)MEM32(vp + 0x144u), (unsigned)MEM8(vp + 0x12cu));
    }
    for (int i = 0; i < BS_LOADUI_WIN_SLOTS; ++i) {
        if (target_vma != s_loadui_win_addr[i]) continue;
        const uint32_t a = bs_loadui_valid(vp) ? vp : 0u;
        fprintf(stderr,
                "[mv#] WIN tick=%llu ev=%s fn=0x%08x obj=0x%08x vp=0x%08x "
                "f13c=0x%08x f140=0x%08x f144=0x%08x f12c=0x%02x\n",
                tick, s_loadui_win_name[i], target_vma, this_vma, a,
                a ? MEM32(a + 0x13cu) : 0u, a ? MEM32(a + 0x140u) : 0u,
                a ? MEM32(a + 0x144u) : 0u, a ? MEM8(a + 0x12cu) : 0u);
        fflush(stderr);
        break;
    }
    fflush(stderr);
}

static void sample_loadui(X86Cpu* cpu, uint32_t target_vma) {
    if (!__atomic_load_n(&s_loadui_alarm_checked, __ATOMIC_ACQUIRE))
        bs_loadui_install_alarm();

    const unsigned long long tick = (unsigned long long)g_bs_tick_count;
    const uint32_t this_vma = ((uint64_t)cpu->esp + 8u <= (uint64_t)g_x86_arena.size)
                            ? MEM32(cpu->esp + 4u) : 0u;
    int slot = -1;
    for (int i = 0; i < BS_LOADUI_SLOTS; ++i)
        if (target_vma == s_loadui_addr[i]) { slot = i; break; }

    /* The viewport tick passes its object at [esp+4]; capture it even when the
     * four close slots are never reached, so the field dump still has a subject. */
    if (slot >= 0 || target_vma == 0x0137fa98u || target_vma == 0x00f87004u) {
        if (bs_loadui_valid(this_vma))
            __atomic_store_n(&s_loadui_vp, this_vma, __ATOMIC_RELAXED);
    }

    bs_loadui_window(tick, __atomic_load_n(&s_loadui_vp, __ATOMIC_RELAXED),
                     target_vma, this_vma);

    if (slot >= 0) {
        const unsigned long long n =
            __atomic_fetch_add(&s_loadui_n[slot], 1ull, __ATOMIC_RELAXED) + 1ull;
        uint64_t expected = 0ull;
        __atomic_compare_exchange_n(&s_loadui_first_tick, &expected,
                                    tick ? tick : 1ull, 0,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        __atomic_store_n(&s_loadui_last_tick, tick, __ATOMIC_RELAXED);
        if (n <= BS_LOADUI_LOG) {
            fprintf(stderr, "[loadui#] CALL %s n=%llu tick=%llu this=0x%08x\n",
                    s_loadui_name[slot], n, tick, this_vma);
            fflush(stderr);
        }
    }

    const unsigned long long bucket = tick / 60ull;
    if (bucket && bucket != __atomic_load_n(&s_loadui_bucket, __ATOMIC_RELAXED) &&
        __atomic_exchange_n(&s_loadui_bucket, bucket, __ATOMIC_ACQ_REL) != bucket) {
        const uint32_t vp = __atomic_load_n(&s_loadui_vp, __ATOMIC_RELAXED);
        if (vp) bs_loadui_fields(vp, tick);
    }
}

/* ---- Task 11: direct UGameEngine::LoadMap call ---------------------------
 * ABI (objdump 0xb07448 + call site 0xb0fe92): cdecl, 5 stack words at entry:
 *   [esp+4] this = UGameEngine*   (Tick 0xb0f6ee passes its this at [ebp+8])
 *   [esp+8] const FURL& InURL     (callee reads url+0x1c as FString Map)
 *   [esp+0xc] UPendingLevel* Pending (0 is guarded at 0xb07fa4/0xb07bab)
 *   [esp+0x10] FString& Error     (written at 0xb07735 / 0xb09219)
 *   [esp+0x14] extra dword        (stored to new World+0x114 at 0xb07f6b)
 * FURL layout from the copy ctor 0xb1c5b4 (and LoadMap's Map use at 0xb075f3,
 * 0xb07ef7): 0x00 FString Protocol, 0x0c FString Host, 0x18 dword Port,
 * 0x1c FString Map, 0x28 TArray<FString> Op, 0x34 FString Portal,
 * 0x40 dword Valid; total 0x44 bytes. Every unused field is zeroed.
 */
static void lm_log_world(const char* phase) {
    const uint32_t cell = 0x01c55b2cu;
    const uint32_t world = mp_ok(cell, 4u) ? MEM32(cell) : 0u;
    char map[64];
    uint32_t name_idx = 0u, name_entry = 0u;
    const int map_ok = world ? gw2_map_name(world, map, sizeof(map),
                                            &name_idx, &name_entry) : 0;
    const uint32_t engine = __atomic_load_n(&s_lm_engine, __ATOMIC_RELAXED);
    const uint32_t f300 = mp_ok(engine, 0x304u) ? MEM32(engine + 0x300u) : 0u;
    fprintf(stderr, "[lm#] after gworld=0x%08x map=%s f300=0x%08x phase=%s tick=%lu\n",
            world, map_ok ? map : "NA", f300, phase,
            (unsigned long)g_bs_tick_count);
    fflush(NULL);
}

/* Disassembly-proven FURL builder shared by BS_LOADMAP and BS_BROWSE:
 * Protocol 0x00, Host 0x0c, Port 0x18, Map 0x1c (FString), Op 0x28
 * (TArray), Portal 0x34, Valid 0x40; total 0x44 bytes. TCHAR is 4 bytes. */
static int bs_build_furl(const char* map_name, const char* protocol,
                          const char* host, int valid,
                          uint32_t* url_out,
                         uint32_t* wide_out, uint32_t* err_out) {
    const uint32_t name_len = (uint32_t)strlen(map_name);
    const uint32_t proto_len = (uint32_t)strlen(protocol);
    const uint32_t host_len = (uint32_t)strlen(host);
    const uint32_t wide_dwords = name_len + 1u;
    const uint32_t proto_dwords = proto_len + 1u;
    const uint32_t wide_vma = bs_arena_alloc(wide_dwords * 4u);
    const uint32_t proto_vma = bs_arena_alloc(proto_dwords * 4u);
    const uint32_t host_vma = bs_arena_alloc((host_len + 1u) * 4u);
    const uint32_t url_vma = bs_arena_alloc(0x44u);
    const uint32_t err_vma = bs_arena_alloc(12u);
    *wide_out = wide_vma; *url_out = url_vma; *err_out = err_vma;
    if (!wide_vma || !proto_vma || !host_vma || !url_vma || !err_vma ||
        (uint64_t)wide_vma + (uint64_t)wide_dwords * 4u > g_x86_arena.size ||
        (uint64_t)proto_vma + (uint64_t)proto_dwords * 4u > g_x86_arena.size ||
        (uint64_t)host_vma + (uint64_t)(host_len + 1u) * 4u > g_x86_arena.size ||
        (uint64_t)url_vma + 0x44u > g_x86_arena.size ||
        (uint64_t)err_vma + 12u > g_x86_arena.size) return 0;
    for (uint32_t i = 0u; i < 0x44u; i += 4u) MEM32(url_vma + i) = 0u;
    for (uint32_t i = 0u; i < 12u; i += 4u) MEM32(err_vma + i) = 0u;
    for (uint32_t i = 0u; i < name_len; ++i)
        MEM32(wide_vma + i * 4u) = (uint32_t)(unsigned char)map_name[i];
    MEM32(wide_vma + name_len * 4u) = 0u;
    for (uint32_t i = 0u; i < proto_len; ++i)
        MEM32(proto_vma + i * 4u) = (uint32_t)(unsigned char)protocol[i];
    MEM32(proto_vma + proto_len * 4u) = 0u;
    for (uint32_t i = 0u; i < host_len; ++i)
        MEM32(host_vma + i * 4u) = (uint32_t)(unsigned char)host[i];
    MEM32(host_vma + host_len * 4u) = 0u;
    /* FURL.Protocol at +0x00, Host at +0x0c, Map at +0x1c, Valid at +0x40. */
    MEM32(url_vma + 0x00u) = proto_vma;
    MEM32(url_vma + 0x04u) = proto_len;
    MEM32(url_vma + 0x08u) = proto_dwords;
    MEM32(url_vma + 0x0cu) = host_vma;
    MEM32(url_vma + 0x10u) = host_len;
    MEM32(url_vma + 0x14u) = host_len + 1u;
    MEM32(url_vma + 0x1cu) = wide_vma;
    MEM32(url_vma + 0x20u) = name_len;
    MEM32(url_vma + 0x24u) = name_len + 1u;
    MEM32(url_vma + 0x40u) = (uint32_t)(valid ? 1 : 0);
    return 1;
}

static void br_decode_wide(uint32_t vma, uint32_t num, char* out, size_t cap) {
    size_t n = 0u;
    out[0] = '\0';
    if (!vma || !mp_ok(vma, 4u)) return;
    if (num > 63u) num = 63u;
    for (uint32_t i = 0u; i < num; ++i) {
        const uint32_t at = vma + i * 4u;
        if (n + 1u >= cap || !mp_ok(at, 4u)) break;
        const uint32_t c = MEM32(at);
        if (!c) break;
        out[n++] = (c >= 0x20u && c < 0x7fu) ? (char)c : '?';
    }
    out[n] = '\0';
}

static void sample_loadmap(X86Cpu* cpu) {
    static __thread int s_in_lm = 0;
    static volatile int s_fired = 0;

    if (!s_loadmap_on || s_in_lm) return;
    if (g_bs_tick_count < s_loadmap_tick) return;

    const unsigned long tick = (unsigned long)g_bs_tick_count;
    const unsigned long lm_thread = (unsigned long)pthread_self();
    const int lm_is_main = pthread_main_np();
    /* Fix round 2: round 1 fired on a guest worker thread; LoadMap pumped
     * AppKit events there and aborted. Only the host main thread (which also
     * drives [sem] first-wait main=1 / ReceiveNextEvent) may make this call.
     * One worker sighting is logged for measurement; the shot is NOT consumed. */
    if (!lm_is_main) {
        static volatile int s_notmain_logged = 0;
        if (!__atomic_exchange_n(&s_notmain_logged, 1, __ATOMIC_ACQ_REL))
            fprintf(stderr, "[lm#] SKIP=NOT_MAIN thread=0x%lx main=0 tick=%lu\n",
                    lm_thread, tick);
        fflush(stderr);
        return;
    }
    if (__atomic_exchange_n(&s_fired, 1, __ATOMIC_ACQ_REL)) return;

    const uint32_t engine = __atomic_load_n(&s_lm_engine, __ATOMIC_RELAXED);
    if (!mp_ok(engine, 0x304u)) {
        fprintf(stderr, "[lm#] map=%s ABORT=NO_ENGINE this=0x%08x "
                "ret=none tick=%lu\n", s_loadmap_name, engine, tick);
        fflush(NULL);
        return;
    }

    uint32_t wide_vma = 0u, url_vma = 0u, err_vma = 0u;
    if (!bs_build_furl(s_loadmap_name, "", "", 0, &url_vma, &wide_vma, &err_vma)) {
        fprintf(stderr, "[lm#] map=%s ABORT=NO_ARENA this=0x%08x "
                "wide=0x%08x url=0x%08x err=0x%08x ret=none tick=%lu\n",
                s_loadmap_name, engine, wide_vma, url_vma, err_vma, tick);
        fflush(NULL);
        return;
    }

    const uint32_t frame_esp = cpu->esp - 24u; /* sentinel + 5 stack args */
    if (frame_esp < 0x1000u || frame_esp > g_x86_arena.stack_top) {
        fprintf(stderr, "[lm#] map=%s ABORT=BAD_STACK url=0x%08x "
                "this=0x%08x frame=0x%08x ret=none tick=%lu\n",
                s_loadmap_name, url_vma, engine, frame_esp, tick);
        fflush(NULL);
        return;
    }
    MEM32(frame_esp)       = 0xdead0071u;
    MEM32(frame_esp + 4u)  = engine;   /* this */
    MEM32(frame_esp + 8u)  = url_vma;  /* a1: const FURL& */
    MEM32(frame_esp + 0xcu) = 0u;      /* a2: UPendingLevel* (null is guarded) */
    MEM32(frame_esp + 0x10u) = err_vma;/* a3: FString& Error */
    MEM32(frame_esp + 0x14u) = 0u;     /* a4: as in the game's Tick call site */

    /* Evidence first: stderr is unbuffered by default on Darwin, and the
     * explicit flush makes the argument line survive a trap inside LoadMap. */
    fprintf(stderr, "[lm#] before this=0x%08x url=0x%08x map=%s "
            "protocol=0x%08x valid=0x%08x arg3=0x%08x arg4=0x0 "
            "thread=0x%lx main=%d tick=%lu\n",
            engine, url_vma, s_loadmap_name, MEM32(url_vma + 0x00u),
            MEM32(url_vma + 0x40u), err_vma, lm_thread, lm_is_main, tick);
    fflush(stderr);

    const X86Cpu saved = *cpu;
    s_in_lm = 1;
    cpu->esp = frame_esp;
    cpu->eip = 0u;
    x86_call(cpu, 0x00b07448u);
    const uint32_t ret = cpu->eax;
    s_in_lm = 0;
    *cpu = saved; /* transparent: restore ESP/regs/flags */

    fprintf(stderr, "[lm#] map=%s url=0x%08x this=0x%08x "
            "args=0x%08x,0x%08x,0x%08x a4=0x0 ret=0x%08x "
            "thread=0x%lx main=%d tick=%lu\n",
            s_loadmap_name, url_vma, engine, url_vma, 0u, err_vma, ret,
            lm_thread, lm_is_main, tick);
    fflush(NULL);
    __atomic_store_n(&s_lm_follow_tick, tick + 60ull, __ATOMIC_RELEASE);
    lm_log_world("call");
}

/* ---- Task 12: Browse - the engine's async travel request -----------------
 * Prologue at 0xb04b02: [ebp+8]=this (UGameEngine*), [ebp+0xc]=const FURL&,
 * [ebp+0x10]=FString& Error (Empty'd at b04b14). No [ebp+0x14] use.
 * The engine's own call in Tick at 0xb10025: [esp]=this, [esp+4]=&FURL,
 * [esp+8]=&Error, call *vtable+0xf8 (word 0x01b21ab0 = 0xb04b02).
 * Browse creates UNetPendingLevel* at engine+0x300; Tick then calls LoadMap
 * at 0xb0fe92 in its own context, where the event pump works.
 */
static void br_log_world(const char* phase, uint32_t ret) {
    const uint32_t cell = 0x01c55b2cu;
    const uint32_t world = mp_ok(cell, 4u) ? MEM32(cell) : 0u;
    char map[64];
    uint32_t name_idx = 0u, name_entry = 0u;
    const int map_ok = world ? gw2_map_name(world, map, sizeof(map),
                                            &name_idx, &name_entry) : 0;
    const uint32_t engine = __atomic_load_n(&s_lm_engine, __ATOMIC_RELAXED);
    const uint32_t f300 = mp_ok(engine, 0x304u) ? MEM32(engine + 0x300u) : 0u;
    if (phase[0] == 'a')
        fprintf(stderr, "[br#] after ret=0x%08x f300=0x%08x gworld=0x%08x "
                "map=%s tick=%lu\n",
                ret, f300, world, map_ok ? map : "NA",
                (unsigned long)g_bs_tick_count);
    else
        fprintf(stderr, "[br#] later tick=%lu f300=0x%08x gworld=0x%08x "
                "map=%s\n",
                (unsigned long)g_bs_tick_count, f300, world,
                map_ok ? map : "NA");
    fflush(NULL);
}

/* Global 0x01c55b30 is an INLINE FString: 0xbbea7b passes its ADDRESS as the
 * second argument of FString::operator== (stub 0x13f6bde = __ZNK7FStringeqERKS_).
 * Read Data/num/max from the cell itself at the probe tick. */
static int br_read_expected_protocol(char* out, size_t cap, uint32_t* num_out) {
    const uint32_t cell = 0x01c55b30u;
    out[0] = '\0';
    *num_out = 0u;
    if (!mp_ok(cell, 12u)) return 0;
    const uint32_t data = MEM32(cell);
    const uint32_t num = MEM32(cell + 4u);
    *num_out = num;
    if (!data || !num) return 0;
    br_decode_wide(data, num, out, cap);
    return out[0] ? 1 : 0;
}

static void sample_browse(X86Cpu* cpu) {
    static __thread int s_in_br = 0;
    static volatile int s_fired = 0;

    if (!s_browse_on || s_in_br) return;
    if (g_bs_tick_count < s_browse_tick) return;

    const unsigned long tick = (unsigned long)g_bs_tick_count;
    const unsigned long br_thread = (unsigned long)pthread_self();
    const int br_is_main = pthread_main_np();
    if (!br_is_main) {
        static volatile int s_notmain_logged = 0;
        if (!__atomic_exchange_n(&s_notmain_logged, 1, __ATOMIC_ACQ_REL))
            fprintf(stderr, "[br#] SKIP=NOT_MAIN thread=0x%lx main=0 tick=%lu\n",
                    br_thread, tick);
        fflush(stderr);
        return;
    }
    if (__atomic_exchange_n(&s_fired, 1, __ATOMIC_ACQ_REL)) return;

    const uint32_t engine = __atomic_load_n(&s_lm_engine, __ATOMIC_RELAXED);
    if (!mp_ok(engine, 0x304u)) {
        fprintf(stderr, "[br#] map=%s ABORT=NO_ENGINE this=0x%08x tick=%lu\n",
                s_browse_name, engine, tick);
        fflush(NULL);
        return;
    }
    char expect_proto[64] = "NA";
    uint32_t expect_len = 0u;
    const int expect_ok = br_read_expected_protocol(expect_proto,
                                                    sizeof(expect_proto),
                                                    &expect_len);
    fprintf(stderr, "[br#] expect protocol=%s len=%u cell_kind=inline tick=%lu\n",
            expect_proto, expect_len, tick);
    fflush(stderr);
    const char* use_protocol = expect_ok ? expect_proto : s_browse_protocol;

    uint32_t wide_vma = 0u, url_vma = 0u, err_vma = 0u;
    if (!bs_build_furl(s_browse_name, use_protocol, s_browse_host, s_browse_valid,
                       &url_vma, &wide_vma, &err_vma)) {
        fprintf(stderr, "[br#] map=%s ABORT=NO_ARENA this=0x%08x "
                "wide=0x%08x url=0x%08x err=0x%08x tick=%lu\n",
                s_browse_name, engine, wide_vma, url_vma, err_vma, tick);
        fflush(NULL);
        return;
    }
    const uint32_t frame_esp = cpu->esp - 16u; /* sentinel + 3 stack args */
    if (frame_esp < 0x1000u || frame_esp > g_x86_arena.stack_top) {
        fprintf(stderr, "[br#] map=%s ABORT=BAD_STACK url=0x%08x "
                "this=0x%08x frame=0x%08x tick=%lu\n",
                s_browse_name, url_vma, engine, frame_esp, tick);
        fflush(NULL);
        return;
    }
    MEM32(frame_esp)       = 0xdead0082u;
    MEM32(frame_esp + 4u)  = engine;    /* this */
    MEM32(frame_esp + 8u)  = url_vma;   /* arg1: const FURL& */
    MEM32(frame_esp + 0xcu) = err_vma;  /* arg2: FString& Error */

    /* Dump every field of the URL we are about to hand to Browse. */
    char br_proto[64] = "NA", br_host[64] = "NA", br_map[64] = "NA",
         br_portal[64] = "NA";
    if (MEM32(url_vma + 0x00u))
        br_decode_wide(MEM32(url_vma + 0x00u), MEM32(url_vma + 0x04u),
                       br_proto, sizeof(br_proto));
    if (MEM32(url_vma + 0x0cu))
        br_decode_wide(MEM32(url_vma + 0x0cu), MEM32(url_vma + 0x10u),
                       br_host, sizeof(br_host));
    if (MEM32(url_vma + 0x1cu))
        br_decode_wide(MEM32(url_vma + 0x1cu), MEM32(url_vma + 0x20u),
                       br_map, sizeof(br_map));
    if (MEM32(url_vma + 0x34u))
        br_decode_wide(MEM32(url_vma + 0x34u), MEM32(url_vma + 0x38u),
                       br_portal, sizeof(br_portal));
    fprintf(stderr, "[br#] url fields protocol=%s host=%s port=%u map=%s "
            "op_num=%u op_max=%u portal=%s valid=%u tick=%lu\n",
            br_proto, br_host, MEM32(url_vma + 0x18u), br_map,
            MEM32(url_vma + 0x2cu), MEM32(url_vma + 0x30u), br_portal,
            MEM32(url_vma + 0x40u), tick);
    fprintf(stderr, "[br#] url protocol=%s host=%s host_num=%u map=%s "
            "valid=%u tick=%lu\n",
            br_proto, br_host, MEM32(url_vma + 0x10u), br_map,
            MEM32(url_vma + 0x40u), tick);
    fflush(stderr);

    /* Evidence before the call: Browse can trap or hand off into Tick. */
    fprintf(stderr, "[br#] before this=0x%08x url=0x%08x map=%s "
            "protocol=0x%08x valid=0x%08x arg2=0x%08x "
            "thread=0x%lx main=%d tick=%lu\n",
            engine, url_vma, s_browse_name, MEM32(url_vma + 0x00u),
            MEM32(url_vma + 0x40u), err_vma, br_thread, br_is_main, tick);
    fflush(stderr);

    const X86Cpu saved = *cpu;
    s_in_br = 1;
    cpu->esp = frame_esp;
    cpu->eip = 0u;
    x86_call(cpu, 0x00b04b02u);
    const uint32_t ret = cpu->eax;
    s_in_br = 0;
    *cpu = saved;

    br_log_world("after", ret);
    __atomic_store_n(&s_br_call_tick, (uint64_t)tick, __ATOMIC_RELEASE);
}

/* ---- Task P6: one global FString patch + one call to 0x111f62a -------------
 * 0x111f62a is a vtable-only menu travel dispatcher. It takes exactly one
 * cdecl stack argument, obj at [ebp+8], reads the map name from the inline
 * FString at 0x1cee370 {Data,num,max} (its helper 0x1291e60 returns that
 * address; byte 0x1cee380 is the one-time init flag), builds
 * L"open %s?MenuSelection=CharacterSelect" with 0x7e7c08 and dispatches via
 * call *0x94(obj) at 0x111f687. The four vtables carrying 0x111f62a at slot 0
 * (0x1b4b620/0x1b7c560/0x1ba5cd0/0x1bb9420) all have 0x11409ac at +0x94.
 * A bounded heap scan finds a live object with one of those vptrs; the probe
 * then patches the FString and makes the single call, restoring all registers.
 */
static void sample_openmap(X86Cpu* cpu) {
    static __thread int s_in_openmap = 0;
    static volatile int s_fired = 0;

    if (!s_openmap_on || s_in_openmap) return;
    if (g_bs_tick_count < s_openmap_tick) return;
    if (__atomic_exchange_n(&s_fired, 1, __ATOMIC_ACQ_REL)) return;

    const unsigned long tick = (unsigned long)g_bs_tick_count;
    const unsigned long thread = (unsigned long)pthread_self();
    static const uint32_t openmap_vtables[4] = {
        0x1b4b620u, 0x1b7c560u, 0x1ba5cd0u, 0x1bb9420u
    };
    const uint32_t heap_lo = 0x04000000u;
    uint32_t heap_top = g_x86_arena.heap_top;
    uint32_t obj = 0u, vt = 0u;
    unsigned long long scanned = 0ull, hits = 0ull;

    /* size is 4096 MB here: truncating it to uint32 would give 0 and an
     * empty scan window. Compare in 64 bits, then clamp. */
    if ((uint64_t)heap_top > g_x86_arena.size) heap_top = (uint32_t)g_x86_arena.size;
    if (heap_top > heap_lo) {
        const uint32_t dwords = (heap_top - heap_lo) / 4u;
        for (uint32_t i = 0u; i < dwords; ++i) {
            const uint32_t addr = heap_lo + i * 4u;
            const uint32_t word = MEM32(addr);
            ++scanned;
            for (int k = 0; k < 4; ++k) {
                uint32_t cvt, a4;
                if (word != openmap_vtables[k]) continue;
                ++hits;
                if (!mp_ok(addr, 0x1b10u)) break;
                cvt = MEM32(addr);
                if (!mp_ok(cvt, 0x98u) || MEM32(cvt + 0x94u) != 0x11409acu) break;
                a4 = MEM32(addr + 0xa4u);
                if (!mp_ok(a4, 0x208u)) break;
                obj = addr; vt = cvt;
                break;
            }
            if (obj) break;
        }
    }
    if (!obj) {
        fprintf(stderr, "[om#] map=%s patched=0x00000000 call=0x111f62a "
                "ret=0x00000000 skip=NO_OBJECT hits=%llu scanned=%llu "
                "tick=%lu th=0x%lx\n",
                s_openmap_name, hits, scanned, tick, thread);
        fflush(NULL);
        return;
    }

    /* One wide TCHAR string (4 bytes per TCHAR) in the guest arena. */
    const uint32_t name_len = (uint32_t)strlen(s_openmap_name);
    const uint32_t wide_dwords = name_len + 1u;
    const uint32_t wide_vma = bs_arena_alloc(wide_dwords * 4u);
    if (!wide_vma || (uint64_t)wide_vma + (uint64_t)wide_dwords * 4u >
                     (uint64_t)g_x86_arena.size) {
        fprintf(stderr, "[om#] map=%s patched=0x00000000 call=0x111f62a "
                "ret=0x00000000 skip=NO_ARENA obj=0x%08x tick=%lu th=0x%lx\n",
                s_openmap_name, obj, tick, thread);
        fflush(NULL);
        return;
    }
    for (uint32_t i = 0u; i < name_len; ++i)
        MEM32(wide_vma + i * 4u) = (uint32_t)(unsigned char)s_openmap_name[i];
    MEM32(wide_vma + name_len * 4u) = 0u;

    /* Coherent 12-byte FString + one-time-init flag; exactly one patch. */
    MEM32(0x1cee370u) = wide_vma;
    MEM32(0x1cee374u) = name_len;
    MEM32(0x1cee378u) = name_len + 1u;
    MEM8(0x1cee380u) = 1u;

    const uint32_t frame_esp = cpu->esp - 16u;
    if (frame_esp < 0x1000u || frame_esp > g_x86_arena.stack_top) {
        fprintf(stderr, "[om#] map=%s patched=0x1cee370 call=0x111f62a "
                "ret=0x00000000 skip=BAD_STACK frame=0x%08x obj=0x%08x tick=%lu\n",
                s_openmap_name, frame_esp, obj, tick);
        fflush(NULL);
        return;
    }
    MEM32(frame_esp)      = 0xdead0061u; /* unique caller sentinel */
    MEM32(frame_esp + 4u) = obj;          /* [ebp+8] at the callee */

    const X86Cpu saved = *cpu;
    s_in_openmap = 1;
    cpu->esp = frame_esp;
    cpu->eip = 0u;
    x86_call(cpu, 0x111f62au);
    const uint32_t ret = cpu->eax;
    s_in_openmap = 0;
    *cpu = saved; /* transparent: restore ESP/regs/flags */

    fprintf(stderr, "[om#] map=%s patched=0x1cee370 data=0x%08x num=%u "
            "call=0x111f62a ret=0x%08x obj=0x%08x vt=0x%08x hits=%llu "
            "scanned=%llu tick=%lu th=0x%lx\n",
            s_openmap_name, wide_vma, name_len, ret, obj, vt, hits, scanned,
            tick, thread);
    fflush(NULL);
}

/* Task P9: BS_WORLD=1 only. The exact UWorld::BeginPlay / ULevel::BeginPlay /
 * InitializeActorsForPlay / AGameInfo::InitGame / USequence::UpdateOp /
 * UWorld::UpdateWorldComponents symbols are absent from the i386 nlist, so the
 * four slots below are resolvable begin-play proxies found by vtable scan:
 * AWorldInfo::OnActorBeginPlay (real), AWorldInfo::PostLevelFullyInitialized
 * (empty stub), UWorld::XSpawnActor (world-exists control, real), and the
 * global-iterator TickActors<UWorld*> instantiator (world tick, real).
 * ponytail: four counters, first three hits each, one SUMMARY at SIGALRM.
 * The handler chains to any previously installed handler so BS_FPS can coexist.
 */
enum { BS_WORLD_SLOTS = 4 };
static const uint32_t s_world_addr[BS_WORLD_SLOTS] = {
    0x00bea054u, /* AWorldInfo::OnActorBeginPlay(AActor&) */
    0x00bea08cu, /* AWorldInfo::PostLevelFullyInitialized(ULevel&) */
    0x010fb3a8u, /* UWorld::XSpawnActor(...) */
    0x00b499bdu  /* TickActors<FDeferredTickList::FGlobalActorIterator>(UWorld*,...) */
};
static const char* const s_world_name[BS_WORLD_SLOTS] = {
    "OnActorBeginPlay", "PostLevelFullyInitialized", "XSpawnActor",
    "TickActorsGlobal"
};
static volatile unsigned long long s_world_n[BS_WORLD_SLOTS];
static volatile int s_world_logged[BS_WORLD_SLOTS];
static volatile int s_world_alarm_checked = 0;
static struct sigaction s_world_prev_alarm;

static void bs_world_alarm(int sig, siginfo_t* info, void* ctx) {
    char buf[256]; char* p = buf;
    p = bs_dlistpop_str(p, "[world#] SUMMARY");
    for (int i = 0; i < BS_WORLD_SLOTS; ++i) {
        p = bs_dlistpop_str(p, " ");
        p = bs_dlistpop_str(p, s_world_name[i]);
        p = bs_dlistpop_str(p, "=");
        p = bs_dlistpop_u64(p, __atomic_load_n(&s_world_n[i], __ATOMIC_RELAXED));
    }
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
    if (s_world_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_world_prev_alarm.sa_sigaction) {
            s_world_prev_alarm.sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (s_world_prev_alarm.sa_handler == SIG_IGN) return;
    _exit(128 + sig);
}

static void bs_world_install_alarm(void) {
    struct sigaction cur;
    if (sigaction(SIGALRM, NULL, &cur) == 0 &&
        (cur.sa_flags & SA_SIGINFO) && cur.sa_sigaction == bs_world_alarm) return;
    struct sigaction sa; memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_world_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_world_prev_alarm);
}

static void sample_world(uint32_t target_vma) {
    if (!__atomic_load_n(&s_world_alarm_checked, __ATOMIC_ACQUIRE)) {
        if (!__atomic_exchange_n(&s_world_alarm_checked, 1, __ATOMIC_ACQ_REL))
            bs_world_install_alarm();  /* main() replaced our constructor handler */
    }
    for (int i = 0; i < BS_WORLD_SLOTS; ++i) {
        if (target_vma != s_world_addr[i]) continue;
        const unsigned long long n =
            __atomic_add_fetch(&s_world_n[i], 1ull, __ATOMIC_RELAXED);
        if (!__atomic_exchange_n(&s_world_logged[i], 1, __ATOMIC_ACQ_REL) || n <= 3ull)
            fprintf(stderr, "[world#] hit=%s n=%llu tick=%lu\n",
                    s_world_name[i], n, (unsigned long)g_bs_tick_count);
        fflush(stderr);
        return;
    }
}

/* Task P10: BS_ASYNC=1 only. Six async map-load stages resolved from the i386
 * nlist: request enqueue/retire/clear/destroy, the engine's async-unload
 * callback, and the pending-level tick. ponytail: six counters, first three hits
 * each, one SUMMARY at SIGALRM. Chains to BS_WORLD/BS_FPS/runner handlers. */
enum { BS_ASYNC_SLOTS = 6 };
static const uint32_t s_async_addr[BS_ASYNC_SLOTS] = {
    0x00b180e8u, /* TArray<FXLoadMapAsyncRequest>::Add - request queued */
    0x00b15d2cu, /* TArray<FXLoadMapAsyncRequest>::Remove - request retired */
    0x00b18006u, /* FXLoadMapAsyncRequest::Clear - request finalise */
    0x00b17f68u, /* FXLoadMapAsyncRequest::~ - request destroyed */
    0x00b1783eu, /* UGameEngine::OnMapUnloadedAsync - completion callback */
    0x009a21e2u  /* UPendingLevel::Tick - pending-level progress */
};
static const char* const s_async_name[BS_ASYNC_SLOTS] = {
    "ReqAdd", "ReqRemove", "ReqClear", "ReqDestroy", "MapUnloadedAsync", "PendingTick"
};
static volatile unsigned long long s_async_n[BS_ASYNC_SLOTS];
static volatile unsigned long long s_async_last_tick[BS_ASYNC_SLOTS];
static volatile int s_async_logged[BS_ASYNC_SLOTS];
static volatile int s_async_alarm_checked = 0;
static struct sigaction s_async_prev_alarm;

static void bs_async_alarm(int sig, siginfo_t* info, void* ctx) {
    char buf[512]; char* p = buf;
    p = bs_dlistpop_str(p, "[async#] SUMMARY ");
    for (int i = 0; i < BS_ASYNC_SLOTS; ++i) {
        if (i) p = bs_dlistpop_str(p, ",");
        p = bs_dlistpop_str(p, s_async_name[i]);
        p = bs_dlistpop_str(p, "=");
        p = bs_dlistpop_u64(p, __atomic_load_n(&s_async_n[i], __ATOMIC_RELAXED));
    }
    /* Completion/finalise timing: last hit's guest tick vs the last
     * FEngineLoop::Tick count (g_bs_tick_count increments on 0x0067e7a6). */
    static const int final_slots[3] = { 1, 2, 4 };
    p = bs_dlistpop_str(p, " final=");
    for (int k = 0; k < 3; ++k) {
        const int i = final_slots[k];
        if (k) p = bs_dlistpop_str(p, ",");
        p = bs_dlistpop_str(p, s_async_name[i]);
        p = bs_dlistpop_str(p, ":last=");
        p = bs_dlistpop_u64(p, __atomic_load_n(&s_async_last_tick[i], __ATOMIC_RELAXED));
    }
    p = bs_dlistpop_str(p, ",engine_tick=");
    p = bs_dlistpop_u64(p, (unsigned long long)g_bs_tick_count);
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
    if (s_async_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_async_prev_alarm.sa_sigaction) {
            s_async_prev_alarm.sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (s_async_prev_alarm.sa_handler == SIG_IGN) return;
    _exit(128 + sig);
}

static void bs_async_install_alarm(void) {
    struct sigaction cur;
    if (sigaction(SIGALRM, NULL, &cur) == 0 &&
        (cur.sa_flags & SA_SIGINFO) && cur.sa_sigaction == bs_async_alarm) return;
    struct sigaction sa; memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_async_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_async_prev_alarm);
}

static void sample_async(uint32_t target_vma) {
    if (!__atomic_load_n(&s_async_alarm_checked, __ATOMIC_ACQUIRE)) {
        if (!__atomic_exchange_n(&s_async_alarm_checked, 1, __ATOMIC_ACQ_REL))
            bs_async_install_alarm();  /* main() replaced our constructor handler */
    }
    for (int i = 0; i < BS_ASYNC_SLOTS; ++i) {
        if (target_vma != s_async_addr[i]) continue;
        const unsigned long long n =
            __atomic_add_fetch(&s_async_n[i], 1ull, __ATOMIC_RELAXED);
        __atomic_store_n(&s_async_last_tick[i],
                         (unsigned long long)g_bs_tick_count, __ATOMIC_RELAXED);
        if (!__atomic_exchange_n(&s_async_logged[i], 1, __ATOMIC_ACQ_REL) || n <= 3ull)
            fprintf(stderr, "[async#] hit=%s n=%llu tick=%lu\n",
                    s_async_name[i], n, (unsigned long)g_bs_tick_count);
        fflush(stderr);
        return;
    }
}

/* P11: BS_LOADFAIL=1 only. Three gate-visible entries: the LoadPackage catch
 * 0x0080feae, the ResetLoaders call 0x008135d2 that the catch invokes at
 * 0x00810412 (both are unnamed in the i386 nlist but have real lifted bodies),
 * and CreateLoader 0x0082c5f2. ponytail: three counters, first five catch/reset
 * hits each, one SUMMARY at SIGALRM. Chains to the other diag/runner handlers. */
enum { BS_LOADFAIL_LOG = 5 };
static volatile unsigned long long s_loadfail_catch_n = 0ull;
static volatile unsigned long long s_loadfail_reset_n = 0ull;
static volatile unsigned long long s_loadfail_create_n = 0ull;
static volatile unsigned long long s_loadfail_window = 0ull;
static volatile unsigned long long s_loadfail_window_n = 0ull;
static volatile unsigned long long s_loadfail_max_window_n = 0ull;
static volatile unsigned long long s_loadfail_first_reset_tick = 0ull;
static volatile unsigned long long s_loadfail_last_reset_tick = 0ull;
static pthread_mutex_t s_loadfail_window_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int s_loadfail_alarm_checked = 0;
static struct sigaction s_loadfail_prev_alarm;

static void bs_loadfail_alarm(int sig, siginfo_t* info, void* ctx) {
    char buf[256]; char* p = buf;
    p = bs_dlistpop_str(p, "[loadfail#] SUMMARY reset=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_loadfail_reset_n, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " create=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_loadfail_create_n, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " max_per_window=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_loadfail_max_window_n, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " first_reset_tick=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_loadfail_first_reset_tick, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " last_reset_tick=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_loadfail_last_reset_tick, __ATOMIC_RELAXED));
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
    if (s_loadfail_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_loadfail_prev_alarm.sa_sigaction) {
            s_loadfail_prev_alarm.sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (s_loadfail_prev_alarm.sa_handler == SIG_IGN) return;
    _exit(128 + sig);
}

static void bs_loadfail_install_alarm(void) {
    struct sigaction cur;
    if (sigaction(SIGALRM, NULL, &cur) == 0 &&
        (cur.sa_flags & SA_SIGINFO) && cur.sa_sigaction == bs_loadfail_alarm) return;
    struct sigaction sa; memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_loadfail_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_loadfail_prev_alarm);
}

static void sample_loadfail(uint32_t target_vma) {
    if (!__atomic_load_n(&s_loadfail_alarm_checked, __ATOMIC_ACQUIRE)) {
        if (!__atomic_exchange_n(&s_loadfail_alarm_checked, 1, __ATOMIC_ACQ_REL))
            bs_loadfail_install_alarm();  /* main() replaced our constructor handler */
    }
    const unsigned long long tick = (unsigned long long)g_bs_tick_count;
    if (target_vma == 0x0080feaeu) {
        const unsigned long long n =
            __atomic_add_fetch(&s_loadfail_catch_n, 1ull, __ATOMIC_RELAXED);
        if (n <= BS_LOADFAIL_LOG)
            fprintf(stderr, "[loadfail#] catch n=%llu tick=%llu\n", n, tick);
        fflush(stderr);
        return;
    }
    if (target_vma == 0x008135d2u) {
        const unsigned long long n =
            __atomic_add_fetch(&s_loadfail_reset_n, 1ull, __ATOMIC_RELAXED);
        unsigned long long expected = 0ull;
        __atomic_compare_exchange_n(&s_loadfail_first_reset_tick, &expected,
                                    tick, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        __atomic_store_n(&s_loadfail_last_reset_tick, tick, __ATOMIC_RELAXED);
        if (n <= BS_LOADFAIL_LOG)
            fprintf(stderr, "[loadfail#] reset n=%llu tick=%llu\n", n, tick);
        fflush(stderr);
        return;
    }
    if (target_vma == 0x0082c5f2u) {
        const unsigned long long window = tick / 60ull;
        __atomic_fetch_add(&s_loadfail_create_n, 1ull, __ATOMIC_RELAXED);
        pthread_mutex_lock(&s_loadfail_window_lock);
        if (window != s_loadfail_window) {
            if (s_loadfail_window_n > s_loadfail_max_window_n)
                s_loadfail_max_window_n = s_loadfail_window_n;
            s_loadfail_window_n = 0ull;
            s_loadfail_window = window;
        }
        s_loadfail_window_n++;
        if (s_loadfail_window_n > s_loadfail_max_window_n)
            s_loadfail_max_window_n = s_loadfail_window_n;
        pthread_mutex_unlock(&s_loadfail_window_lock);
    }
}

/* Task 2b: eight shallowest NOLIFT import-stub aliases. Each address has no
 * x86_sub_<addr> body but DOES have x86_register(<addr>, x86_sub_<real>) in a
 * shard, so it dispatches to a real lifted function rather than MISSING.
 * Returns are not available at call entry: the only observable value is cpu->eax
 * at the next x86_call from the caller's frame (cpu->esp >= entry esp). Nested
 * calls are skipped; a target with no subsequent call has no observable return.
 * ponytail: two log lines per address, one atomic counter each, one SIGALRM dump.
 */
enum { BS_NOLIFT_N = 8, BS_NOLIFT_LOG = 2 };
static const uint32_t s_nolift_addr[BS_NOLIFT_N] = {
    0x013f488cu, /* TSet<TMapBase<UComponent*...>>::~TSet, depth 1 */
    0x013fb5a6u, /* TSet<TMapBase<UObject*...>>::~TSet,  depth 1 */
    0x013f9428u, /* UObject::GetName() const,              depth 2 */
    0x013f4dbau, /* UObject::AllocateFromPermanentPool,   depth 2 */
    0x013f50f0u, /* UClass::GetConfigName() const,         depth 2 */
    0x013f5132u, /* TMultiMap<FName,FConfigValue>::MultiFind, depth 2 */
    0x013f4ea4u, /* TSet<TMapBase<FName,FConfigValue...>>::FindId, depth 2 */
    0x013f171eu  /* FString::FString(wchar_t const*),      depth 2 */
};
static const char* const s_nolift_name[BS_NOLIFT_N] = {
    "TSet<UComponent>::~TSet", "TSet<UObject>::~TSet",
    "UObject::GetName", "UObject::AllocateFromPermanentPool",
    "UClass::GetConfigName", "TMultiMap<FName,FConfigValue>::MultiFind",
    "TSet<FConfigValue>::FindId", "FString::FString(wchar_t const*)"
};
static volatile unsigned long long s_nolift_n[BS_NOLIFT_N];
static volatile int s_nolift_alarm_checked = 0;
static struct sigaction s_nolift_prev_alarm;
static __thread int s_nolift_pending = -1;
static __thread unsigned long long s_nolift_pending_n = 0ull;
static __thread unsigned long long s_nolift_pending_tick = 0ull;
static __thread uint32_t s_nolift_pending_esp = 0u;

static void bs_nolift_alarm(int sig, siginfo_t* info, void* ctx) {
    char buf[512]; char* p = buf; int i;
    p = bs_dlistpop_str(p, "[nl#] SUMMARY ");
    for (i = 0; i < BS_NOLIFT_N; ++i) {
        p = bs_dlistpop_hex32(p, s_nolift_addr[i]);
        p = bs_dlistpop_str(p, "=");
        p = bs_dlistpop_u64(p, __atomic_load_n(&s_nolift_n[i], __ATOMIC_RELAXED));
        if (i + 1 < BS_NOLIFT_N) p = bs_dlistpop_str(p, ",");
    }
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
    if (s_nolift_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_nolift_prev_alarm.sa_sigaction) {
            s_nolift_prev_alarm.sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (s_nolift_prev_alarm.sa_handler == SIG_IGN) return;
    _exit(128 + sig);
}

static void bs_nolift_install_alarm(void) {
    struct sigaction cur;
    if (sigaction(SIGALRM, NULL, &cur) == 0 &&
        (cur.sa_flags & SA_SIGINFO) && cur.sa_sigaction == bs_nolift_alarm) return;
    struct sigaction sa; memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_nolift_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_nolift_prev_alarm);
}

static void sample_nolift(X86Cpu* cpu, uint32_t target_vma) {
    int i;
    if (!__atomic_load_n(&s_nolift_alarm_checked, __ATOMIC_ACQUIRE)) {
        if (!__atomic_exchange_n(&s_nolift_alarm_checked, 1, __ATOMIC_ACQ_REL))
            bs_nolift_install_alarm();  /* main() replaced our constructor handler */
    }
    if (s_nolift_pending >= 0 && cpu->esp >= s_nolift_pending_esp) {
        const int idx = s_nolift_pending;
        const unsigned long long n = s_nolift_pending_n;
        const unsigned long long tick = s_nolift_pending_tick;
        const uint32_t ret = cpu->eax;
        s_nolift_pending = -1;
        if (n <= BS_NOLIFT_LOG)
            fprintf(stderr, "[nl#] fn=0x%08x name=%s n=%llu tick=%llu ret=0x%08x\n",
                    s_nolift_addr[idx], s_nolift_name[idx], n, tick, ret);
        fflush(stderr);
    }
    for (i = 0; i < BS_NOLIFT_N; ++i) {
        if (target_vma != s_nolift_addr[i]) continue;
        const unsigned long long n =
            __atomic_add_fetch(&s_nolift_n[i], 1ull, __ATOMIC_RELAXED);
        if (n <= BS_NOLIFT_LOG && s_nolift_pending < 0) {
            s_nolift_pending = i;
            s_nolift_pending_n = n;
            s_nolift_pending_tick = (unsigned long long)g_bs_tick_count;
            s_nolift_pending_esp = cpu->esp;
        }
        return;
    }
}

/* BS_IND=1 only. 0x007fb5b1 is the one indirect dispatch in Init; its lifted
 * call site is identified by the pushed return address 0x007fb5b3. The guest
 * global cell 0x01a3d5b0 is read only through loop_probe_word (arena-guarded).
 * ponytail: one target table, two guarded reads, no state machine. */
enum { BS_IND_MAX = 8 };
static volatile uint32_t s_ind_target[BS_IND_MAX];
static volatile unsigned long long s_ind_n[BS_IND_MAX];
static volatile int s_ind_slots = 0, s_ind_alarm_checked = 0;
static volatile uint32_t s_ind_arg = 0u, s_ind_arg_vptr = 0u;
static volatile int s_gw10 = 0, s_gw200 = 0;
static struct sigaction s_ind_prev_alarm;

static void bs_ind_alarm(int sig, siginfo_t* info, void* ctx) {
    char buf[256]; char* p = buf; int i;
    const int slots = __atomic_load_n(&s_ind_slots, __ATOMIC_RELAXED);
    p = bs_dlistpop_str(p, "[ind#] SUMMARY targets=");
    p = bs_dlistpop_u64(p, (unsigned long long)slots);
    p = bs_dlistpop_str(p, " list=");
    for (i = 0; i < slots && i < BS_IND_MAX; ++i) {
        if (i) p = bs_dlistpop_str(p, ",");
        p = bs_dlistpop_hex32(p, __atomic_load_n(&s_ind_target[i], __ATOMIC_RELAXED));
    }
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
    if (s_ind_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_ind_prev_alarm.sa_sigaction) {
            s_ind_prev_alarm.sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (s_ind_prev_alarm.sa_handler == SIG_IGN) return;
    _exit(128 + sig);
}

static void bs_ind_install_alarm(void) {
    struct sigaction cur;
    if (sigaction(SIGALRM, NULL, &cur) == 0 &&
        (cur.sa_flags & SA_SIGINFO) && cur.sa_sigaction == bs_ind_alarm) return;
    struct sigaction sa; memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_ind_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_ind_prev_alarm);
}

static void sample_ind(X86Cpu* cpu, uint32_t target_vma) {
    int i, slot = -1;
    if (!__atomic_load_n(&s_ind_alarm_checked, __ATOMIC_ACQUIRE)) {
        if (!__atomic_exchange_n(&s_ind_alarm_checked, 1, __ATOMIC_ACQ_REL))
            bs_ind_install_alarm();  /* main() replaced the constructor handler */
    }
    if (MEM32(cpu->esp) != 0x007fb5b3u) return;   /* the Init indirect call only */
    for (i = 0; i < BS_IND_MAX; ++i)
        if (__atomic_load_n(&s_ind_target[i], __ATOMIC_RELAXED) == target_vma) { slot = i; break; }
    if (slot < 0) {
        int old = __atomic_load_n(&s_ind_slots, __ATOMIC_RELAXED);
        if (old >= BS_IND_MAX) return;
        if (!__atomic_compare_exchange_n(&s_ind_slots, &old, old + 1, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
        slot = old;
        __atomic_store_n(&s_ind_target[slot], target_vma, __ATOMIC_RELAXED);
    }
    const unsigned long long n = __atomic_add_fetch(&s_ind_n[slot], 1ull, __ATOMIC_RELAXED);
    if (n == 1ull) {
        const uint32_t arg = MEM32(cpu->esp + 4u);   /* edi: the one stack argument */
        __atomic_store_n(&s_ind_arg, arg, __ATOMIC_RELAXED);
        __atomic_store_n(&s_ind_arg_vptr, loop_probe_word(arg, 0u), __ATOMIC_RELAXED);
        fprintf(stderr, "[ind#] target=0x%08x n=%llu tick=%lu\n",
                target_vma, n, (unsigned long)g_bs_tick_count);
        fflush(stderr);
    }
}

static void sample_gw(void) {
    const unsigned long tick = (unsigned long)g_bs_tick_count;
    const int which = tick >= 200ul ? 1 : tick >= 10ul ? 0 : -1;
    if (which < 0) return;
    if (__atomic_exchange_n(which ? &s_gw200 : &s_gw10, 1, __ATOMIC_ACQ_REL)) return;
    /* Cell 0x01a3d5b0 is a pointer cell: disassembly at 0x0067dd29 dereferences
     * it twice and calls vtable slots 0x78/0x7c. Every read stays inside the arena. */
    const uint32_t cell = MEM32(0x01a3d5b0u);
    const uint32_t gw = cell ? loop_probe_word(cell, 0u) : 0u;
    const uint32_t engcell = MEM32(0x01a3d5a4u);
    const uint32_t eng = engcell ? loop_probe_word(engcell, 0u) : 0u;
    char gwtxt[24];
    if (gw) snprintf(gwtxt, sizeof(gwtxt), "0x%08x", gw);
    else strcpy(gwtxt, "NULL");
    fprintf(stderr,
            "[gw#] tick=%lu gworld=%s bBegunPlay=NA viewport_vptr=0x%08x "
            "cell=0x%08x c59c=0x%08x c5a4=0x%08x c5a8=0x%08x engine=0x%08x\n",
            tick, gwtxt,
            (unsigned int)__atomic_load_n(&s_ind_arg_vptr, __ATOMIC_RELAXED),
            cell, MEM32(0x01a3d59cu), engcell, MEM32(0x01a3d5a8u), eng);
    fflush(stderr);
}

/* ---- Task 5: BS_GWORLD=1: one proven global, null guard at every hop ---------
 * GWorld cell 0x01c55b2c holds the live UWorld*: 0x00bc7364 reads it and
 * passes it as the this pointer to 0x007fb700; 0x00b342f6 passes the same
 * value as this to UWorld::SetCheckpointGuidForSpawnedActor; 0x00b0fed6
 * derefs the alias pointer cell 0x01a3d6b4 and passes the result to 0x00b27814,
 * the callee of UWorld::XSpawnActor. No WorldInfo/bBegunPlay field offset is
 * disassembly-proven in this image, so those fields stay NA (no guessing).
 * The map package name IS supported: FUN_007fb700 walks Outer (+0x14) to the
 * outermost package; UObject::GetName reads FName at +0x18; FNameEntry stores
 * its string at +0x10 with a wide flag at +0x8 (0x0081887c/0x008475f4). */
static volatile int s_gw2_flags[3];

static uint32_t gw2_word(uint32_t at) {
    const volatile uint32_t* p = (const volatile uint32_t*)MEMPTR(at);
    return p ? (uint32_t)*p : 0u;
}

static int gw2_map_name(uint32_t world, char* out, size_t cap,
                        uint32_t* idx_out, uint32_t* entry_out) {
    uint32_t obj = world;
    out[0] = '\0';
    *idx_out = 0u;
    *entry_out = 0u;
    for (int hop = 0; hop < 16; ++hop) {
        if (!mp_ok(obj, 0x20u)) return 0;
        const uint32_t next = gw2_word(obj + 0x14u);
        if (!next || !mp_ok(next, 0x20u)) break;
        obj = next;
    }
    if (!mp_ok(obj, 0x20u)) return 0;
    const uint32_t idx = gw2_word(obj + 0x18u);
    *idx_out = idx;
    if (idx == 0u || idx > 0x100000u) return 0;
    /* 0x00818887: mov 0x1c3ccf0,%ecx ; mov (%ecx,%eax,4),%eax
     * The global is a pointer to the FNameEntry table, not the table itself. */
    const uint32_t table = gw2_word(0x01c3ccf0u);
    if (!mp_ok(table, 4u)) return 0;
    const uint32_t slot = table + idx * 4u;
    if (!mp_ok(slot, 4u)) return 0;
    const uint32_t entry = gw2_word(slot);
    *entry_out = entry;
    if (!mp_ok(entry, 0x14u)) return 0;
    const int wide = (MEM8(entry + 8u) & 1u) != 0;
    size_t n = 0u;
    for (size_t k = 0u; k + 1u < cap && k < 64u; ++k) {
        const uint32_t at = entry + 0x10u + (uint32_t)k * (wide ? 2u : 1u);
        if (!mp_ok(at, wide ? 2u : 1u)) break;
        const uint32_t ch = wide ? (uint32_t)MEM16(at) : (uint32_t)MEM8(at);
        if (!ch) break;
        out[n++] = (ch >= 0x20u && ch < 0x7fu) ? (char)ch : '?';
    }
    out[n] = '\0';
    return n != 0u;
}


/* ---- Task 3 / p25: BS_FINALISE=<tick> real finalisation call, single shot ---
 * The previous tasks wrote engine+0x3a7 by hand. This calls the ENGINE's own
 * finalisation body instead, so its remaining stores (clear +0x500, apply
 * state 0x13facfa(+0x51c, arg), +0x528 = [+0x4d4]) run too.
 *
 * Writer A FUN_00f6fc20(eax=engine, [esp+4]=engine, [esp+8]=byte, [esp+12]=dword)
 *   0x00f6fc2b  cmp byte [ebp+0x10],1 / jnz 0x00f6fccb   <- the only typed gate
 *   0x00f6fc35  mov byte [edi+0x3a7],1
 *   0x00f6fc43  [edi+0x1bc] test/je -> 0x00f6fce7 ; else 0x1401c7e + test -> same
 *   0x00f6fce7  lea [edi+0x51c] ; push edi ; call 0x00f6fd34   (Writer B)
 * Writer B FUN_00f6fd34 THIS(ecx) with (eax=[esp+4]=engine, [esp+8]=engine+0x51c):
 *   [0] [ecx+0x3a7] != 2   [1] [ecx+0x508] == 0
 *   [2] [ecx+0x500] ? 0x13f6bde(+0x280,arg) : 0   -> 0 splits: clear +0x500,
 *       0x13facfa(+0x51c,arg), +0x528=[+0x4d4], then set +0x3a7=1 at 0x00f6fdb5.
 * ABI verified from the shipped bytes: both are cdecl (prologue 55 89 e5, epilogue
 * RET with plain ADD ESP / POP in between) so the CALLER pops; A's only caller
 * 0x00ef3f9a (the script thunk) shrinks its 1-byte member with MOVZX before
 * pushing it, i.e. the callee reads one byte and compares it to 1 -- passing the
 * thunk's own 1 equals the scripted 'a loading screen has just closed' call.
 * The guest shutdown gate reads THIS+0x3a7, the same object A uses as edi.
 *
 * FRAME NOTE: the scratch frame is written BELOW the current esp
 * (frame_esp = cpu->esp - 24), and *cpu = saved restores REGISTERS ONLY -- those
 * 24 bytes are not put back. The guest return address of the b0c936 call lives at
 * [esp] and is overwritten by our sentinel; no lifted body reads it after the call
 * returns, but the clobber is real and is recorded here rather than hidden. */
/* The four-site census, armed by BS_FINALISE alone (NOT by BS_SET3A7, whose
 * counters only increment inside sample_set3a7). Prints at hit time because the
 * SIGALRM summaries do not fire in this build, so a count that is never printed
 * would be zero-by-absence -- exactly the defect this replaces.
 * Site/return pairs are s_g3_site[]/s_g3_ret[] (0x00b0f755/..f78e + 0x00b0ffb6). */
static int s_fin_census_target(uint32_t ret_pushed) {
    for (int i = 0; i < BS_G3_SITES; ++i)
        if (ret_pushed == s_g3_ret[i]) return i;
    return -1;
}

static void fin_census(X86Cpu* cpu, uint32_t target_vma) {
    if (!mp_ok(cpu->esp, 4u)) return;
    const int i = s_fin_census_target(MEM32(cpu->esp));
    if (i < 0) return;
    const unsigned long long n =
        __atomic_add_fetch(&s_fin_census[i], 1ull, __ATOMIC_RELAXED);
    const uint32_t e = s_fin_engine;
    fprintf(stderr,
            "[fin#] census site=0x%08x ret=0x%08x target=0x%08x n=%llu tick=%llu f3a7=0x%02x\n",
            s_g3_site[i], s_g3_ret[i], target_vma, n,
            (unsigned long long)g_bs_tick_count,
            (e && mp_ok(e, 0x3a8u)) ? (unsigned)MEM8(e + 0x3a7u) : 0xffu);
    fflush(stderr);
}

static void sample_finalise(X86Cpu* cpu, uint32_t target_vma) {
    static __thread int s_in_fin = 0;
    if (!s_fin_on || s_in_fin) return;
    const unsigned long long tick = (unsigned long long)g_bs_tick_count;
    fin_census(cpu, target_vma);
    if (target_vma != 0x00b0c936u) return;

    /* After the call: report the state the engine writer left behind.
     * s_fin_engine is set just before the call, and s_fin_ticks_left is an
     * independent per-tick budget, so this does not depend on s_fin_done
     * (which is already non-zero at the call tick). */
    /* Per-tick readout of the engine byte AFTER our call, for ticks 2..6. It reads
     * the object we called on, independent of the single-shot bookkeeping. */
    if (s_fin_engine && tick >= s_fin_tick + 1ull && tick <= s_fin_tick + 5ull) {
        const uint32_t e = __atomic_load_n(&s_fin_engine, __ATOMIC_RELAXED);
        fprintf(stderr, "[fin#] after tick=%llu obj=0x%08x f3a7=0x%02x f500=0x%08x f528=0x%08x\n",
                tick, e, (unsigned)MEM8(e + 0x3a7u), (unsigned)MEM32(e + 0x500u),
                (unsigned)MEM32(e + 0x528u));
        fflush(stderr);
    }
    if (__atomic_load_n(&s_fin_wait, __ATOMIC_RELAXED)) {
        const uint32_t obj = __atomic_load_n(&s_fin_engine, __ATOMIC_RELAXED);
        const long step = (long)(tick - s_fin_done);
        if (obj && mp_ok(obj, 0x52cu) && s_fin_ticks_left > 0 && tick >= s_fin_tick) {
            s_fin_ticks_left--;
            /* Same decode helper sample_gw2 uses, so the map identity is measured here. */
            static char fin_map[64];
            const uint32_t fin_gw = mp_ok(0x01c55b2cu, 4u) ? MEM32(0x01c55b2cu) : 0u;
            uint32_t fm_idx = 0u, fm_entry = 0u;
            fin_map[0] = '\0';
            if (fin_gw)
                (void)gw2_map_name(fin_gw, fin_map, sizeof(fin_map), &fm_idx, &fm_entry);
            __atomic_fetch_add(&s_fin_calls, 1ull, __ATOMIC_RELAXED);
            fprintf(stderr,
                    "[fin#] state tick=%llu step=%ld obj=0x%08x f3a7=0x%02x f500=0x%08x "
                    "f508=0x%08x f51c=0x%08x f528=0x%08x gworld=0x%08x gworld_map=%s\n",
                    tick, step, obj, (unsigned)MEM8(obj + 0x3a7u),
                    (unsigned)MEM32(obj + 0x500u), (unsigned)MEM32(obj + 0x508u),
                    (unsigned)MEM32(obj + 0x51cu), (unsigned)MEM32(obj + 0x528u),
                    (unsigned)MEM32(0x01c55b2cu), fin_map);
            fflush(stderr);
        }
        if (s_fin_ticks_left == 0) s_fin_wait = 0;
        return;
    }

    if (tick < s_fin_tick) return;
    if (__atomic_exchange_n(&s_fin_done, tick + 1ull, __ATOMIC_ACQ_REL)) return;

    const uint32_t obj = mp_ok(cpu->esp + 4u, 4u) ? MEM32(cpu->esp + 4u) : 0u;
    const uint32_t frame_esp = cpu->esp - 24u;
    if (!obj || !mp_ok(obj, 0x52cu) ||
        frame_esp < 0x1000u || frame_esp > g_x86_arena.stack_top) {
        fprintf(stderr, "[fin#] skip tick=%llu obj=0x%08x frame=0x%08x (guard)\n",
                tick, obj, frame_esp);
        fflush(stderr);
        return;
    }

    fprintf(stderr,
            "[fin#] pre tick=%llu obj=0x%08x f3a7=0x%02x f3a8=0x%02x f1bc=0x%08x "
            "f500=0x%08x f508=0x%08x f51c=0x%08x f4d4=0x%08x -> call 0x00f6fc20"
            "(engine=0x%08x,err=1,frame=0x%08x)\n",
            tick, obj, (unsigned)MEM8(obj + 0x3a7u), (unsigned)MEM8(obj + 0x3a8u),
            (unsigned)MEM32(obj + 0x1bcu), (unsigned)MEM32(obj + 0x500u),
            (unsigned)MEM32(obj + 0x508u), (unsigned)MEM32(obj + 0x51cu),
            (unsigned)MEM32(obj + 0x4d4u), obj, frame_esp);
    fflush(stderr);

    /* BS_FINALISE_SKIP=1 (guarded no-op arm): every guard and every pre-call read
     * happens exactly as in the real arm, but no guest call is made. Separates a
     * crash caused by the CALL from one caused by merely arming this probe. */
    if (s_fin_skip) {
        __atomic_store_n(&s_fin_engine, obj, __ATOMIC_RELAXED);
        __atomic_store_n(&s_fin_wait, 1, __ATOMIC_RELEASE);
        fprintf(stderr, "[fin#] skipped target=%c tick=%llu obj=0x%08x f3a7=0x%02x (no call)\n",
                s_fin_target, tick, obj, (unsigned)MEM8(obj + 0x3a7u));
        fflush(stderr);
        return;
    }

    /* Return-slot value. 0 = 0xdead0004, 1 = g_bs_tick_count (the value the guest
     * loop also uses as its quit sentinel). */
    const char* goal_env = getenv("BS_FINALISE_GOAL");
    const unsigned long long goal = (goal_env && *goal_env)
                                  ? strtoull(goal_env, NULL, 10) : 0ull;
    MEM32(frame_esp)       = (goal == 1ull) ? (uint32_t)g_bs_tick_count : 0xdead0004u;
    /* Measured A-arm mapping (callee 0x00f6fc20): arg0 = engine,
     * arg1 = dword (the shim's [ebp-4]), arg2 = the script byte
     * ([ebp+0x10] at the callee, fed by movzbl -0x5(%ebp)), arg3 = dword.
     * (argN counted from 0: arg0 = this at [ebp+8]; arg2 = [ebp+0x10] =
     * MEM32(frame_esp+12))
     * This arm as written passes the byte one slot early and is RETIRED
     * (stored 0 through 0xf6fccb); the untested correct shape would be
     * (engine, 0, 1, 0). */
    MEM32(frame_esp + 4u)  = obj;   /* arg0 = this: UGameEngine* (A: ->edi ; B: THIS) */
    MEM32(frame_esp + 8u)  = (s_fin_target == 'B') ? (obj + 0x51cu)  /* arg1: ctx */
                                                   : 1u;             /* arg1 (= MEM32(frame_esp+8)): dword slot (value 1 here -- one slot early, RETIRED) */
    MEM32(frame_esp + 12u) = 0u;    /* arg2 (= MEM32(frame_esp+12) = callee [ebp+0x10]): script-byte slot (0 here -- RETIRED) */

    const uint32_t target = (s_fin_target == 'B') ? 0x00f6fd34u : 0x00f6fc20u;
    __atomic_store_n(&s_fin_engine, obj, __ATOMIC_RELAXED); /* the after-ticks read this */
    __atomic_store_n(&s_fin_wait, 1, __ATOMIC_RELEASE);
    const X86Cpu saved = *cpu;
    /* The 16 bytes the scratch frame occupies are the GAME's: [esp] and beyond at
     * this point belong to the b0c936 call site. Snapshot them and put them back --
     * *cpu = saved restores registers only, never memory. */
    uint32_t frame_saved[4];
    for (int k = 0; k < 4; ++k) frame_saved[k] = MEM32(frame_esp + 4u * (uint32_t)k);
    /* Re-entrancy: every other forced-x86_call probe in this file brackets its call
     * with an injected-call flag so the diag hooks (which run inside x86_call) do not
     * re-enter this probe or recursively fire on the guest code we invoke. */
    const int was_in_call = s_in_fin;
    s_in_fin = 1;
    cpu->esp = frame_esp;
    cpu->eip = 0u;
    if (s_fin_target == 'B') cpu->ecx = obj;  /* B is __thiscall: THIS in ecx */
    x86_call(cpu, target);
    s_in_fin = was_in_call;
    const uint32_t ret_candidate = cpu->eax; /* eax-at-return, not a typed result */
    for (int k = 0; k < 4; ++k) MEM32(frame_esp + 4u * (uint32_t)k) = frame_saved[k];
    *cpu = saved;

    fprintf(stderr,
            "[fin#] called=0x%08x target=%c args=0x%08x,0x%08x,0 ret=0x%08x(candidate)"
            " tick=%llu f3a7_after=0x%02x f500_after=0x%08x f528_after=0x%08x\n",
            target, s_fin_target, obj,
            (s_fin_target == 'B') ? (obj + 0x51cu) : 1u, ret_candidate, tick,
            (unsigned)MEM8(obj + 0x3a7u), (unsigned)MEM32(obj + 0x500u),
            (unsigned)MEM32(obj + 0x528u));
    fflush(stderr);
}

/* ---- Task 4b: BS_WORLDINFO AWorldInfo snapshot (Fact A), no Fact B guessing ---
 * Reads the identity the engine's own cast performs (0x00b49786):
 *   0xb4979c  movzx edx, word [esi+0xc4]   ; esi = MEM32(0x1a402c0), the base class
 *   0xb497a3  mov   edi, [ecx+0x20]        ; the object's Class
 *   0xb497a6  movzx edi, word [edi+0xc4]   ; its id word
 *   0xb497bb  cmp edi, edx + (u16)[esi+0xc6]  ; inclusive range test
 * The base is read through the pointer, exactly as the engine does -- hard-coding
 * 0x1b324e0 would be the guess this probe exists to avoid. */

static int wi_class_id(uint32_t obj) {
    if (!obj || !mp_ok(obj, 0x24u)) return -1;
    const uint32_t cls = gw2_word(obj + 0x20u);
    if (!cls || !mp_ok(cls, 0xc8u)) return -1;
    return (int)MEM16(cls + 0xc4u);
}

static void wi_snapshot(unsigned long long tick) {
    const int slot = s_wi_taken;
    if (slot < 0 || slot >= BS_WI_SAMPLES) return;
    s_wi_taken++;
    /* TWO cells, deliberately read side by side (fix round 1, C1). 0x1c543e0 is
     * GEngine, NOT a UWorld: [fin#] obj and [wi#] worldE are the same pointer in the
     * same run, its +0x2a4 is the viewport client, and +0x1b0/+0x1b4 is an engine
     * TArray (external answer A1: GamePlayers). 0x01c55b2c is the GWorld cell the
     * earlier tasks traced; its +0x1b0/+0x1b4 is NOT UWorld::Actors, so neither
     * count below is an actor count (see the retraction in task-4b-report.md).
     * The field names keep their historical spelling so cited log lines stay valid. */
    const uint32_t world  = gw2_word(0x01c55b2cu);
    const uint32_t worldE = gw2_word(0x1c543e0u);
    const int same_world = (world != 0u && world == worldE);
    /* The +0x1b0/+0x1b4 walk is applied to both cells for comparison only. Neither
     * count is an actor count; the real UWorld::PersistentLevel->Actors array has not
     * been read yet (see the retraction in task-4b-report.md). */
    uint32_t infoE = 0u;
    const char* whyE = "ok";
    if (!worldE) { whyE = "no worldE"; }
    else if (!mp_ok(worldE, 0x1b8u)) { whyE = "worldE unmapped"; }
    else if (gw2_word(worldE + 0x1b4u) == 0u) { whyE = "countE==0"; }
    else if (gw2_word(worldE + 0x1b0u) == 0u) { whyE = "arrayE==0"; }
    else {
        const uint32_t arrE = gw2_word(worldE + 0x1b0u);
        if (!mp_ok(arrE, 4u)) { whyE = "arrayE unmapped"; }
        else { infoE = gw2_word(arrE); if (!infoE) whyE = "actorE[0]==0"; }
    }
    uint32_t info = 0u;
    const char* why = "ok";
    if (!world) { why = "no GWorld"; }
    else if (!mp_ok(world, 0x1b8u)) { why = "world unmapped"; }
    else if (gw2_word(world + 0x1b4u) == 0u) { why = "count==0"; }
    else if (gw2_word(world + 0x1b0u) == 0u) { why = "array==0"; }
    else {
        const uint32_t arr = gw2_word(world + 0x1b0u);
        if (!mp_ok(arr, 4u)) { why = "array unmapped"; }
        else {
            info = gw2_word(arr);
            if (!info) why = "actor[0]==0";
            else if (!mp_ok(info, BS_WI_SPAN)) why = "info unmapped";
        }
    }
    /* Cast<AWorldInfo>, read the way 0x00b49786 does. */
    /* 0x00b49794 mov edx,[0x1a402c0] / 0x00b4979a mov esi,[edx] -- TWO derefs. The
     * id/width come from the SECOND level; reading the cell value directly gave a
     * bogus base (28036/1189) and rejected everything. Corrected here. */
    const uint32_t base_cell = gw2_word(0x01a402c0u);
    const uint32_t base_cls = (base_cell && mp_ok(base_cell, 4u)) ? gw2_word(base_cell) : 0u;
    int base_id = -1, base_width = 0, obj_id = -1;
    if (base_cls && mp_ok(base_cls, 0xc8u)) {
        base_id = (int)MEM16(base_cls + 0xc4u);
        base_width = (int)MEM16(base_cls + 0xc6u);
    }
    if (info) obj_id = wi_class_id(info);
    const int in_range = (info && obj_id >= 0 && base_id >= 0 &&
                          obj_id >= base_id && obj_id <= base_id + base_width);
    s_wi_ptr[slot] = info;
    s_wi_have_ptr[slot] = (info && mp_ok(info, BS_WI_SPAN)) ? 1 : 0;
    if (s_wi_have_ptr[slot])
        for (uint32_t k = 0u; k < BS_WI_SPAN; ++k) s_wi_snap[slot][k] = MEM8(info + k);
    else
        memset(s_wi_snap[slot], 0, BS_WI_SPAN);
    /* LEVEL is info+0x2c (0x00ae32c1) -- a DIFFERENT object's bit, corroboration only. */
    const uint32_t level = (info && mp_ok(info, 0x30u)) ? gw2_word(info + 0x2cu) : 0u;
    const int level_live = (level && mp_ok(level, 0x24cu)) ?
                           ((MEM8(level + 0x24au) & 0x2u) != 0) : -1;
    fprintf(stderr,
            "[wi#] tick=%llu slot=%d world=0x%08x worldE=0x%08x sameWorld=%d "
            "countE=%u count=%u array=0x%08x info=0x%08x "
            "clsid=%d base_cls=0x%08x base_id=%d width=%d isWorldInfo=%s level=0x%08x "
            "level24a2=%d why=%s\n",
            tick, slot, world, worldE, same_world,
            mp_ok(worldE, 0x1b8u) ? gw2_word(worldE + 0x1b4u) : 0u,
            gw2_word(world + 0x1b4u),
            mp_ok(world, 0x1b8u) ? gw2_word(world + 0x1b0u) : 0u, info, obj_id,
            base_cls, base_id, base_width,
            info ? (in_range ? "1" : "0") : "NA",   /* NA when there is no object to test */
            level, level_live, why);
    {
        int idE = -1;
        uint32_t levelE = 0u;
        int liveE = -1;
        if (infoE) {
            idE = wi_class_id(infoE);
            levelE = mp_ok(infoE, 0x30u) ? gw2_word(infoE + 0x2cu) : 0u;
            liveE = (levelE && mp_ok(levelE, 0x24cu)) ? ((MEM8(levelE + 0x24au) & 0x2u) != 0) : -1;
        }
        const int inE = (infoE && idE >= 0 && base_id >= 0 &&
                         idE >= base_id && idE <= base_id + base_width);
        fprintf(stderr,
                "[wi#] tick=%llu ENGINE worldE=0x%08x infoE=0x%08x clsidE=%d isWorldInfoE=%s "
                "levelE=0x%08x level24a2E=%d whyE=%s\n",
                tick, worldE, infoE, idE,
                infoE ? (inE ? "1" : "0") : "NA", levelE, liveE, whyE);
        fflush(stderr);
    }
    fflush(stderr);
}

/* The snapshot diff: which offsets changed between consecutive samples. This is
 * the deliverable -- it NAMES what the bytes did; it does not name bBegunPlay. */
static void wi_report_diff(void) {
    for (int a = 1; a < s_wi_taken; ++a) {
        if (!s_wi_have_ptr[a - 1] || !s_wi_have_ptr[a]) continue;
        if (s_wi_ptr[a - 1] != s_wi_ptr[a]) {
            fprintf(stderr, "[wi#] diff %d->%d SKIPPED: different object 0x%08x vs 0x%08x\n",
                    a - 1, a, s_wi_ptr[a - 1], s_wi_ptr[a]);
            continue;
        }
        char changed[512];
        char* p = changed;
        int n = 0;
        for (uint32_t off = 0u; off < BS_WI_SPAN; off += 4u) {
            const uint32_t va = (uint32_t)s_wi_snap[a - 1][off] |
                                ((uint32_t)s_wi_snap[a - 1][off + 1] << 8) |
                                ((uint32_t)s_wi_snap[a - 1][off + 2] << 16) |
                                ((uint32_t)s_wi_snap[a - 1][off + 3] << 24);
            const uint32_t vb = (uint32_t)s_wi_snap[a][off] |
                                ((uint32_t)s_wi_snap[a][off + 1] << 8) |
                                ((uint32_t)s_wi_snap[a][off + 2] << 16) |
                                ((uint32_t)s_wi_snap[a][off + 3] << 24);
            if (va == vb) continue;
            n++;
            const int w = snprintf(p, (size_t)(changed + sizeof(changed) - p),
                                   " +0x%03x=%08x>%08x", (unsigned)off, va, vb);
            if (w <= 0) break;
            p += (w < (int)(changed + sizeof(changed) - p)) ? w
                 : (int)(changed + sizeof(changed) - p - 1);
        }
        if (p == changed) p = bs_dlistpop_str(p, " (none)");
        *p++ = '\n';
        (void)!write(2, changed, (size_t)(p - changed));
        fprintf(stderr, "[wi#] diff %d->%d obj=0x%08x changed_dwords=%d\n",
                a - 1, a, s_wi_ptr[a], n);
        fflush(stderr);
    }
}

static void sample_worldinfo(void) {
    if (!s_wi_on || s_wi_taken >= s_wi_nticks || s_wi_taken >= BS_WI_SAMPLES) return;
    const unsigned long long tick = (unsigned long long)g_bs_tick_count;
    if (tick < s_wi_ticks[s_wi_taken]) return;
    wi_snapshot(tick);
    if (s_wi_taken == s_wi_nticks) wi_report_diff();
}

/* ---- Task 5: BS_INPUT=<tick>, ONE engine-level key event --------------
 * Vertices confirmed by disassembly (not re-derived):
 *  0x00c07934 the marshaller: 0x00c07947 call 0x00b01840 (client), 0x00c0794c
 *     mov ecx,[eax] / 0x00c0794e mov ecx,[ecx+0x98] / 0x00c0797c call ecx
 *     -> the slot is __thiscall: ECX = the object whose vptr is [client].
 *  0x00c07954/0x5a  the FName arrives as two dwords [ebp+0x14],[ebp+0x18],
 *     copied into a qword onto the callee's stack -- the 8-byte {Index,Number}
 *     shape, not a string pointer.
 *  0x0090f1b6 FViewportClient::InputKey reads those same two dwords at
 *     [ebp+0x14]/[ebp+0x18], then Amount float at +0x20, bGamepad at +0x24.
 *  cdecl arg layout therefore: [esp]=ret, +4 FViewport*, +8 ControllerId,
 *     +0xc FName.Index, +0x10 FName.Number, +0x14 EInputEvent,
 *     +0x18 FLOAT Amount, +0x1c UBOOL bGamepad.
 * The index is resolved at RUN TIME from the name table (never hardcoded);
 * if "Enter" is not found, nothing is called. */
/* Decode FName index -> string with the same table/entry layout gw2_map_name uses. */
static int ik_name_string(uint32_t idx, char* out, size_t cap) {
    out[0] = '\0';
    if (idx == 0u || idx > 0x100000u) return 0;
    const uint32_t table = gw2_word(0x01c3ccf0u);
    if (!table || !mp_ok(table, 4u)) return 0;
    const uint32_t slot = table + idx * 4u;
    if (!mp_ok(slot, 4u)) return 0;
    const uint32_t entry = gw2_word(slot);
    if (!entry || !mp_ok(entry, 0x14u)) return 0;
    const int wide = (MEM8(entry + 8u) & 1u) != 0;
    size_t n = 0u;
    for (size_t k = 0u; k + 1u < cap && k < 64u; ++k) {
        const uint32_t at = entry + 0x10u + (uint32_t)k * (wide ? 2u : 1u);
        if (!mp_ok(at, wide ? 2u : 1u)) break;
        const uint32_t ch = wide ? (uint32_t)MEM16(at) : (uint32_t)MEM8(at);
        if (!ch) break;
        out[n++] = (ch >= 0x20u && ch < 0x7fu) ? (char)ch : '?';
    }
    out[n] = '\0';
    return n != 0u;
}

/* ---- Task 1 (uworld-layout): BS_ULAYOUT, derive (off_PersistentLevel, off_Actors) ---
 * The predicate is the whole artifact: a candidate pair is accepted only if SIX
 * invariants hold with guarded reads at every hop. Both Outer proofs are mandatory
 * (never relaxed):  PL->Outer == GWorld  and  actor[0]->Outer == PL.
 * The GEngine cell 0x1c543e0 is used ONLY as the negative control.
 * Silent when the knob is unset; single-shot; never writes to a guest object. */

/* guest object name: FName index at +0x18, table cell 0x01c3ccf0, entry string +0x10. */
static int ul_obj_name(uint32_t obj, char* out, size_t cap) {
    out[0] = '\0';
    if (!obj || !mp_ok(obj, 0x1cu)) return 0;
    return ik_name_string(gw2_word(obj + 0x18u), out, cap);
}

/* guest object class name: UObject::Class at +0x20, then its own FName at +0x18. */
static int ul_class_name(uint32_t obj, char* out, size_t cap) {
    out[0] = '\0';
    if (!obj || !mp_ok(obj, 0x24u)) return 0;
    const uint32_t cls = gw2_word(obj + 0x20u);
    if (!cls || !mp_ok(cls, 0x1cu)) return 0;
    return ik_name_string(gw2_word(cls + 0x18u), out, cap);
}

typedef struct {
    uint32_t pl, actors_data, a0, num;
    int outer_ok, a0_outer_ok;
    char pl_name[64], a0_name[64], a0_class[64];
} ul_hit;

/* Step 2 body. Before this existed the stub returned 0, which made the selftest read
 * PASS by accident (the GEngine candidate is also rejected by a stub) -- see the report. */
/**
 * The predicate. Returns 1 only when all SIX invariants hold; every hop is a guarded
 * read, and the two Outer proofs are never relaxed. `h` (optional) receives the
 * observed values for the [ul#] cand line.
 */
static int ul_ok(uint32_t gw, uint32_t off_pl, uint32_t off_act, ul_hit* h) {
    if (ul_stub_mode) return 0;   /* forced reject-everything, for the selftest's own control */
    if (!gw || !mp_ok(gw, 0x24u)) return 0;
    if (!mp_ok(gw + off_pl, 4u)) return 0;
    const uint32_t pl = gw2_word(gw + off_pl);
    if (!pl || pl == gw || !mp_ok(pl, 0x20u)) return 0;          /* (1) */
    const int outer_ok = (gw2_word(pl + 0x14u) == gw);           /* (2) */
    if (!outer_ok) return 0;
    char pl_name[64];
    if (!ul_obj_name(pl, pl_name, sizeof(pl_name))) return 0;
    if (strcmp(pl_name, "PersistentLevel") != 0) return 0;       /* (3) */
    if (!mp_ok(pl + off_act, 8u)) return 0;
    const uint32_t num  = gw2_word(pl + off_act + 4u);           /* (4) */
    const uint32_t data = gw2_word(pl + off_act);
    if (num < 1u || !data || !mp_ok(data, 4u)) return 0;
    if (!mp_ok(pl + off_act + 8u, 4u)) return 0;                 /* max must be sane too */
    const uint32_t maxn = gw2_word(pl + off_act + 8u);
    if (maxn < num) return 0;
    const uint32_t a0 = gw2_word(data);                          /* (5) */
    if (!a0 || !mp_ok(a0, 0x24u)) return 0;
    const int a0_outer_ok = (gw2_word(a0 + 0x14u) == pl);
    if (!a0_outer_ok) return 0;
    char a0_name[64], a0_class[64];
    if (!ul_obj_name(a0, a0_name, sizeof(a0_name))) return 0;
    if (!ul_class_name(a0, a0_class, sizeof(a0_class))) return 0;
    /* (6) The class must be a WorldInfo. The NAME check is a containment test, not a
     * prefix test: this game's actual class is XWorldInfo (BioShock Infinite's
     * UXWorldInfo-style subclass), so requiring a leading "WorldInfo" rejected the
     * only true candidate and produced status=NONE. Both still require the string. */
    if (strstr(a0_class, "WorldInfo") == 0) return 0;
    if (strstr(a0_name, "WorldInfo") == 0) return 0;
    if (h) {
        memset(h, 0, sizeof(*h));
        h->pl = pl; h->actors_data = data; h->a0 = a0; h->num = num;
        h->outer_ok = outer_ok; h->a0_outer_ok = a0_outer_ok;
        snprintf(h->pl_name, sizeof(h->pl_name), "%s", pl_name);
        snprintf(h->a0_name, sizeof(h->a0_name), "%s", a0_name);
        snprintf(h->a0_class, sizeof(h->a0_class), "%s", a0_class);
    }
    return 1;
}

/* The selftest also proves the predicate can ACCEPT: the same call against the real
 * GWorld must return 1 for some pair, otherwise "reject_engine=1" would prove nothing.
 * (The brief's Step-1 stub could not distinguish these -- see the report.) */
static void ul_selftest_run(void) {
    const uint32_t gwrld = gw2_word(0x01c55b2cu);
    const uint32_t engine = gw2_word(0x01c543e0u);
    ul_hit h; memset(&h, 0, sizeof(h));
    const int eng_ok = engine ? ul_ok(engine, 0x1b0u, 0x28u, &h) : 0;
    const int reject_engine = engine ? (eng_ok ? 0 : 1) : 1;
    memset(&h, 0, sizeof(h));
    const int wrld_ok = gwrld ? ul_ok(gwrld, 0x3cu, 0x28u, &h) : 0;   /* the accepted pair */
    fprintf(stderr, "[ul#] SELFTEST reject_engine=%d status=%s engine=0x%08x gworld=0x%08x\n",
            reject_engine, (reject_engine == 1 && wrld_ok == 1) ? "PASS" : "FAIL",
            engine, gwrld);
    fprintf(stderr, "[ul#] SELFTEST probe wrld_ok=%d gworld_accepts=%d pair=(0x3c,0x28) "
            "stub=%d pl=0x%08x num=%u a0=0x%08x a0_class='%s'\n",
            wrld_ok, wrld_ok, ul_stub_mode, h.pl, h.num, h.a0, h.a0_class);
    fflush(stderr);
}

static void ul_scan(const char* label, uint32_t pl_lo, uint32_t pl_hi,
                    uint32_t ac_lo, uint32_t ac_hi, int* tried, int* accepts) {
    const uint32_t gw = gw2_word(0x01c55b2cu);
    if (!gw) {
        fprintf(stderr, "[ul#] RESULT status=NONE tried=0 why=no GWorld (%s)\n", label);
        return;
    }
    for (uint32_t op = pl_lo; op <= pl_hi; op += 4u) {
        for (uint32_t oa = ac_lo; oa <= ac_hi; oa += 4u) {
            ul_hit h;
            (*tried)++;
            if (!ul_ok(gw, op, oa, &h)) continue;
            (*accepts)++;
            fprintf(stderr,
                    "[ul#] cand pl_off=0x%02x pl=0x%08x pl_name=%s outer_ok=%d "
                    "actors_off=0x%02x num=%u a0=0x%08x a0_name=%s a0_class=%s a0_outer_ok=%d "
                    "[%s]\n",
                    (unsigned)op, h.pl, h.pl_name[0] ? h.pl_name : "?", h.outer_ok,
                    (unsigned)oa, h.num, h.a0, h.a0_name[0] ? h.a0_name : "?",
                    h.a0_class[0] ? h.a0_class : "?", h.a0_outer_ok, label);
        }
    }
}

/* BS_ULAYOUT_DEBUG=1: for each candidate, report WHICH invariant stopped it, so a
 * status=NONE is diagnosable from data instead of guessed at. Read-only. */
static void ul_probe_checks(const char* tag, uint32_t gw, uint32_t off_pl, uint32_t off_act) {
    char buf[320]; char* p = buf;
    const uint32_t pl = mp_ok(gw + off_pl, 4u) ? gw2_word(gw + off_pl) : 0u;
    char nm[64]; nm[0] = '\0';
    const int named = (pl && mp_ok(pl, 0x1cu)) ? ul_obj_name(pl, nm, sizeof(nm)) : 0;
    const uint32_t outer = (pl && mp_ok(pl, 0x18u)) ? gw2_word(pl + 0x14u) : 0u;
    const uint32_t num = (pl && mp_ok(pl + off_act, 8u)) ? gw2_word(pl + off_act + 4u) : 0u;
    const uint32_t data = (pl && mp_ok(pl + off_act, 8u)) ? gw2_word(pl + off_act) : 0u;
    const uint32_t maxn = (pl && mp_ok(pl + off_act + 8u, 4u)) ? gw2_word(pl + off_act + 8u) : 0u;
    const uint32_t a0 = (data && mp_ok(data, 4u)) ? gw2_word(data) : 0u;
    p += snprintf(p, (size_t)(buf + sizeof(buf) - p),
                  "[ul#] chk %s pl_off=0x%02x ac_off=0x%02x gw=0x%08x pl=0x%08x",
                  tag, (unsigned)off_pl, (unsigned)off_act, gw, pl);
    p += snprintf(p, (size_t)(buf + sizeof(buf) - p),
                  " pl_outer=0x%08x outer_ok=%d name='%s' num=%u max=%u max_ok=%d"
                  " data=0x%08x a0=0x%08x",
                  outer, (outer == gw), named ? nm : "?", num, maxn,
                  (maxn >= num && num >= 1u), data, a0);
    if (a0 && mp_ok(a0, 0x24u)) {
        char an[64], ac[64]; an[0] = ac[0] = '\0';
        ul_obj_name(a0, an, sizeof(an));
        ul_class_name(a0, ac, sizeof(ac));
        p += snprintf(p, (size_t)(buf + sizeof(buf) - p),
                      " a0_outer=0x%08x a0_name='%s' a0_class='%s'",
                      gw2_word(a0 + 0x14u), an[0] ? an : "?", ac[0] ? ac : "?");
    }
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
}

static void sample_ulayout(void) {
    if (!s_ul_on || s_ul_done) return;
    if ((unsigned long long)g_bs_tick_count < s_ul_tick) return;
    s_ul_done = 1;
    if (s_ul_selftest) { ul_selftest_run(); return; }
    if (s_ul_debug) {
        const uint32_t gw = gw2_word(0x01c55b2cu);
        fprintf(stderr, "[ul#] debug gworld=0x%08x tick=%llu\n", gw,
                (unsigned long long)g_bs_tick_count);
        /* A few representative pairs plus every pl_off against the common Actors offsets. */
        for (uint32_t op = 0x24u; op <= 0x80u; op += 4u) {
            ul_probe_checks("p1", gw, op, 0x28u);
        }
        fflush(stderr);
    }
    int tried = 0, accepts = 0;
    ul_scan("pass1", 0x24u, 0x80u, 0x20u, 0x60u, &tried, &accepts);
    if (accepts == 0) {
        /* R4: exactly ONE second pass, widened windows. Outer proofs stay mandatory. */
        fprintf(stderr, "[ul#] pass1 NONE -> one widened pass per R4\n");
        ul_scan("pass2", 0x24u, 0xA0u, 0x20u, 0x80u, &tried, &accepts);
    }
    fprintf(stderr, "[ul#] RESULT tried=%d accepts=%d status=%s\n",
            tried, accepts, accepts > 0 ? "OK" : "NONE");
    fflush(stderr);
}

/* ---- Task 2 (uworld-layout): BS_UBEGIN, bracket the LoadMap setter ----------------
 * Task 1's working pair (off_pl=0x3C, off_act=0x28) supplies the live a0. This group
 * never re-derives it: it asks ul_ok() for the same object and then watches that
 * object's first 0x400 bytes across three moments.
 *
 * R2: the BEFORE snapshot is the first moment the invariant scan succeeds -- NOT
 * LoadMap entry, where the new AWorldInfo does not yet exist. Arming is the first
 * call into 0x00b07448; while pending the scan runs at most once per 4096 x86_call
 * invocations (R3) plus immediately after the GWorld cell changes.
 * POST  = the 0x00ae2ae0 call whose return address is 0x00b099e3, i.e. immediately
 *         after `or byte [esi+0x3a8],1` at 0x00b099cf.
 * LATE  = ticks 1 and 200.
 * Silent when unset; single-shot; never writes to a guest object. */
#define BS_UB_SPAN 0x400u
enum { UB_ENTRY = 0, UB_MID = 1, UB_LATE1 = 2, UB_LATE200 = 3, UB_LATE800 = 4,
       UB_NPHASE = 5 };
static uint8_t s_ub_snap[UB_NPHASE][BS_UB_SPAN];
static int s_ub_have[UB_NPHASE];
static uint32_t s_ub_obj = 0u;
static unsigned long long s_ub_armed = 0ull;    /* 0 = not armed yet */
static unsigned long long s_ub_calls = 0ull;    /* x86_call counter since arming */
static uint32_t s_ub_gw_seen = 0u;
static int s_ub_done = 0;
static int s_ub_reported = 0;
static int s_ub_snap_printed[5] = {0, 0, 0, 0, 0};

static uint32_t ub_dword(const uint8_t* base, uint32_t off) {
    return (uint32_t)base[off] | ((uint32_t)base[off + 1] << 8) |
           ((uint32_t)base[off + 2] << 16) | ((uint32_t)base[off + 3] << 24);
}

/* The classifier, BIT-LEVEL and EXHAUSTIVE. For every dword in the range:
 *     newly_set = mid    & ~before   (bits that went 0 -> 1 across the gate)
 *     cleared   = before & ~mid      (bits that went 1 -> 0 across the gate)
 *     late      = late-time value    (tick 800)
 * Every dword with newly_set != 0 is a candidate and is emitted; nothing collapses
 * to a first hit. `mask` is ALWAYS a bit mask (newly_set), never an observed
 * dword value -- downstream consumers read it literally. */
typedef struct {
    uint32_t off, before, mid, late, newly_set, cleared;
} ub_cand;

#define BS_UB_MAXCANDS 64
static ub_cand s_ub_cands[BS_UB_MAXCANDS];
static int s_ub_ncands = 0;
static ub_cand s_ub_clears[BS_UB_MAXCANDS];
static int s_ub_nclears = 0;

static void ub_scan_bits(const uint8_t* before, const uint8_t* mid, const uint8_t* late) {
    s_ub_ncands = 0; s_ub_nclears = 0;
    if (s_ub_stub) {
        /* MISLABELLING stub: roles swapped, and it reports an observed dword where a
         * mask belongs. A real classifier must reject exactly this. */
        s_ub_cands[0] = (ub_cand){0x44u, 0u, 0x08u, 0x00u, 0x08u, 0x08u}; s_ub_ncands = 1;
        s_ub_clears[0] = (ub_cand){0x40u, 0u, 0x04u, 0x04u, 0x04u, 0x04u}; s_ub_nclears = 1;
        return;
    }
    for (uint32_t off = 0u; off + 4u <= BS_UB_SPAN; off += 4u) {
        const uint32_t b = ub_dword(before, off);
        const uint32_t m = ub_dword(mid, off);
        const uint32_t l = ub_dword(late, off);
        const uint32_t ns = m & ~b;
        const uint32_t cl = b & ~m;
        if (ns != 0u && s_ub_ncands < BS_UB_MAXCANDS) {
            s_ub_cands[s_ub_ncands++] = (ub_cand){off, b, m, l, ns, cl};
        }
        if (cl != 0u && s_ub_nclears < BS_UB_MAXCANDS) {
            s_ub_clears[s_ub_nclears++] = (ub_cand){off, b, m, l, ns, cl};
        }
    }
}

/* Selftest verdict: offset 0x40 must appear as a candidate with newly_set == 0x4
 * (the MASK), and offset 0x44 must appear in the cleared set. */
static int ub_selftest_check(void) {
    int saw_bp = 0, saw_su = 0;
    for (int i = 0; i < s_ub_ncands; ++i)
        if (s_ub_cands[i].off == 0x40u && s_ub_cands[i].newly_set == 0x4u) saw_bp = 1;
    for (int i = 0; i < s_ub_nclears; ++i)
        if (s_ub_clears[i].off == 0x44u) saw_su = 1;
    return saw_bp && saw_su;
}

/* The selftest plants a pair (0x40: 0->0x4->0x4 stays; 0x44: 0->0x8->0 clears). */
static void ub_selftest_run(void) {
    static uint8_t b[BS_UB_SPAN], m[BS_UB_SPAN], l[BS_UB_SPAN];
    memset(b, 0, sizeof(b)); memset(m, 0, sizeof(m)); memset(l, 0, sizeof(l));
    /* 0x40: 0 -> 0x4 -> 0x4  (newly_set = 0x4, never cleared)  = bBegunPlay-shaped
     * 0x44: 0x8 -> 0 -> 0    (cleared = 0x8 at the gate)        = bStartup-shaped
     * The clear needs a NON-ZERO before, else cleared = before & ~mid is 0 and no
     * bStartup-shaped dword can be found at all. */
    b[0x44] = 0x08; m[0x44] = 0x00; l[0x44] = 0x00;
    m[0x40] = 0x04; l[0x40] = 0x04;
    ub_scan_bits(b, m, l);
    const int ok = ub_selftest_check();
    char bp_s[24] = "none", su_s[24] = "none";
    for (int i = 0; i < s_ub_ncands; ++i)
        if (s_ub_cands[i].off == 0x40u && s_ub_cands[i].newly_set == 0x4u)
            snprintf(bp_s, sizeof(bp_s), "0x40/mask=0x04");
    for (int i = 0; i < s_ub_nclears; ++i)
        if (s_ub_clears[i].off == 0x44u) snprintf(su_s, sizeof(su_s), "0x44");
    fprintf(stderr, "[ub#] SELFTEST status=%s cands=%d cleared=%d bp=%s su=%s stub=%d "
            "expect=bp=0x40/mask=0x04,su=0x44\n",
            ok ? "PASS" : "FAIL", s_ub_ncands, s_ub_nclears, bp_s, su_s, s_ub_stub);
    fflush(stderr);
}

/* Task 2 Step 2: the snapshot machinery.
 * R2 -- the BEFORE copy is taken the first time the invariant scan succeeds, not at
 * LoadMap entry: on a cold boot the new AWorldInfo does not exist yet when
 * 0x00b07448 is entered. R3 -- while pending, the scan is attempted at most once
 * per 4096 x86_call invocations, plus immediately after GWorld's cell changes. */
static void ub_take(int phase) {
    if (s_ub_have[phase] || !s_ub_obj) return;
    if (!mp_ok(s_ub_obj, BS_UB_SPAN)) {
        fprintf(stderr, "[ub#] phase=%d obj=0x%08x UNMAPPED (no snapshot)\n", phase, s_ub_obj);
        fflush(stderr);
        return;
    }
    for (uint32_t k = 0u; k < BS_UB_SPAN; ++k) s_ub_snap[phase][k] = MEM8(s_ub_obj + k);
    s_ub_have[phase] = 1;
    if (!s_ub_snap_printed[phase]) {   /* each phase prints exactly once */
        s_ub_snap_printed[phase] = 1;
        fprintf(stderr, "[ub#] snap phase=%d obj=0x%08x tick=%llu taken=1\n",
                phase, s_ub_obj, (unsigned long long)g_bs_tick_count);
        fflush(stderr);
    }
}

/* Emit one line per bit-level candidate and per cleared dword, then RESULT. */
static void ub_report(void) {
    if (s_ub_reported) return;
    s_ub_reported = 1;
    if (!s_ub_have[UB_ENTRY] || !s_ub_have[UB_MID] || !s_ub_have[UB_LATE800]) {
        fprintf(stderr, "[ub#] RESULT status=NONE have entry=%d mid=%d late1=%d late200=%d late800=%d\n",
                s_ub_have[UB_ENTRY], s_ub_have[UB_MID], s_ub_have[UB_LATE1],
                s_ub_have[UB_LATE200], s_ub_have[UB_LATE800]);
        fflush(stderr);
        return;
    }
    ub_scan_bits(s_ub_snap[UB_ENTRY], s_ub_snap[UB_MID], s_ub_snap[UB_LATE800]);
    for (int i = 0; i < s_ub_ncands; ++i) {
        const ub_cand* c = &s_ub_cands[i];
        fprintf(stderr, "[ub#] cand off=0x%03x before=%08x mid=%08x late=%08x "
                "newly_set=0x%08x cleared=0x%08x\n",
                c->off, c->before, c->mid, c->late, c->newly_set, c->cleared);
    }
    for (int i = 0; i < s_ub_nclears; ++i) {
        const ub_cand* c = &s_ub_clears[i];
        fprintf(stderr, "[ub#] clear off=0x%03x before=%08x mid=%08x late=%08x "
                "newly_set=0x%08x cleared=0x%08x\n",
                c->off, c->before, c->mid, c->late, c->newly_set, c->cleared);
    }
    /* setbits="off:mask,mask; off:mask" -- the surviving-bit list, built from
     * newly_set values that are STILL set in the late snapshot. */
    char sb[512]; size_t n = 0u; int late_kept = 0;
    sb[0] = '\0';
    for (int i = 0; i < s_ub_ncands; ++i) {
        const ub_cand* c = &s_ub_cands[i];
        const uint32_t still = c->newly_set & c->late;
        if (!still) continue;
        late_kept++;
        n += (size_t)snprintf(sb + n, sizeof(sb) - n, "%s0x%03x:0x%08x",
                              n ? "; " : "", c->off, still);
        if (n >= sizeof(sb) - 1) break;
    }
    if (!sb[0]) snprintf(sb, sizeof(sb), "none");
    const char* status = (s_ub_ncands == 0) ? "NONE"
                       : (s_ub_nclears == 0) ? "CANDIDATES" : "OK";
    fprintf(stderr, "[ub#] RESULT cands=%d setbits=\"%s\" cleared=%d late_kept=%d status=%s\n",
            s_ub_ncands, sb, s_ub_nclears, late_kept, status);
    fflush(stderr);
}
/* The pending scan: find a0 through Task 1's predicate, never by re-deriving it. */
static int ub_try_scan(void) {
    const uint32_t gw = gw2_word(0x01c55b2cu);
    if (!gw) return 0;
    ul_hit h;
    if (!ul_ok(gw, 0x3cu, 0x28u, &h)) return 0;
    s_ub_obj = h.a0;
    return s_ub_obj != 0u;
}

static void sample_ubegin(X86Cpu* cpu, uint32_t target_vma) {
    if (!s_ub_on || s_ub_done) return;
    if (s_ub_selftest) { s_ub_done = 1; ub_selftest_run(); return; }
    const unsigned long long tick = (unsigned long long)g_bs_tick_count;

    /* arming: the first call into LoadMap 0x00b07448 */
    if (s_ub_armed == 0ull && target_vma == 0x00b07448u) {
        s_ub_armed = 1ull;
        fprintf(stderr, "[ub#] armed at LoadMap entry tick=%llu\n", tick);
        fflush(stderr);
    }
    if (s_ub_armed == 0ull) return;

    /* POST: the 0x00ae2ae0 call whose return address is 0x00b099e3 -- the call right
     * after `or byte [esi+0x3a8],1` at 0x00b099cf. Return address is [esp] at entry. */
    if (target_vma == 0x00ae2ae0u) {
        const uint32_t ret = mp_ok(cpu->esp, 4u) ? MEM32(cpu->esp) : 0u;
        if (ret == 0x00b099e3u && s_ub_have[UB_ENTRY] && !s_ub_have[UB_MID]) {
            ub_take(UB_MID);
        }
    }

    /* LATE snapshots at ticks 1 and 200. */
    if (tick >= 1ull && !s_ub_have[UB_LATE1]) ub_take(UB_LATE1);
    if (tick >= 200ull && !s_ub_have[UB_LATE200]) ub_take(UB_LATE200);
    /* I2: the window is extended to tick 800 so a "cleared later" claim would have a
     * sample behind it instead of an assumption (X86_ALARM=20 reaches ~1100 ticks). */
    /* I2: reach as far as the run actually goes. X86_ALARM=20 ends at ~420 ticks on
     * this box, so 800 was unreachable and the "cleared later" question would have
     * had no sample behind it. LATE phase = tick 400, inside the window. */
    if (tick >= 400ull && !s_ub_have[UB_LATE800]) {
        ub_take(UB_LATE800);
        ub_report();
        s_ub_done = 1;
        return;
    }

    if (!s_ub_have[UB_ENTRY]) {
        s_ub_calls++;
        const uint32_t gw_now = gw2_word(0x01c55b2cu);
        const int gw_changed = (gw_now != s_ub_gw_seen);
        s_ub_gw_seen = gw_now;
        if (gw_changed || (s_ub_calls % 4096ull) == 0ull) {
            if (ub_try_scan()) ub_take(UB_ENTRY);   /* R2: the BEFORE is here */
        }
        return;
    }
}

/* ---- Task 2 (frontend bring-up): BS_CHAIN, the loader-chain verdict ---------------
 * Three falsifiable questions from the external answers (A1/A2, B1, C2):
 *   A1/A2  is 0x005d5e60 a shared per-player funnel called TWICE (cert at tick 0,
 *          modal at tick 3) with DISTINCT `this`? Distinct this falsifies Task 1's
 *          one-call reading.
 *   B1     did ___cxa_throw fire DURING the cert call? (BS_CONFIG_TOLERANT only
 *          covers StaticFindObject, so it cannot mask a loader-path throw.)
 *   C2     is the modal post-finalisation timing? Arm 3 moves finalisation to
 *          tick 50 and sees whether the modal follows.
 * Silent when unset; single-shot per address; never writes to a guest object. */
static unsigned long long s_ch_entered[4];      /* per-address entry counts */
static uint32_t s_ch_this[8];                   /* distinct-this ring */
static int s_ch_nthis = 0;
static unsigned long long s_ch_modal_tick = 0ull;
static unsigned long long s_ch_modal_ticks[8];
static int s_ch_nmodal = 0;
static int s_ch_cert = 0;                       /* 0 UNKNOWN, 1 THREW, 2 NO-THROW */
static int s_ch_cert_open = 0;
static uint32_t s_ch_cert_sp = 0u;
static uint32_t s_ch_cert_ret = 0u;
static uint32_t s_ch_cert_this = 0u;
static unsigned long long s_ch_cert_tick = 0ull;
static int s_ch_cert_threw = 0;
static int s_ch_cert_window_done = 0;
/* Task 2 fix round 2: the window is a MAIN-THREAD window. On this port every guest
 * thread shares one address space, so an entry from another thread can present an
 * sp higher than our entry_sp and close the window early; a throw on another
 * thread can likewise look "inside". Only the thread that opened the window may
 * close it or be scored against it. */
static unsigned long s_ch_cert_tid = 0ul;
static int s_ch_cert_chain_seen = 0;   /* a tick-0 throw was walked */
static int s_ch_cert_unwalkable = 0;   /* a tick-0 throw's chain could not be read */
static unsigned long long s_ch_funnel_calls = 0ull;

static const uint32_t BS_CH_ADDR[4] = {0x005d5e60u, 0x005ca20cu, 0x005c9c5cu, 0x005d6274u};
static const char* BS_CH_NAME[4] = {"funnel", "loadmovie", "loadswf", "funnel_caller"};

static void ch_note_this(uint32_t t) {
    if (!t) return;
    for (int i = 0; i < s_ch_nthis; ++i)
        if (s_ch_this[i] == t) return;
    if (s_ch_nthis < 8) s_ch_this[s_ch_nthis++] = t;
}

static void ch_entry(X86Cpu* cpu, uint32_t addr, int slot) {
    const unsigned long long tick = (unsigned long long)g_bs_tick_count;
    const uint32_t sp = cpu->esp;
    const uint32_t ret = mp_ok(sp, 4u) ? MEM32(sp) : 0u;
    const uint32_t self = mp_ok(sp + 4u, 4u) ? MEM32(sp + 4u) : 0u;
    /* `this` is the thiscall argument only when it points into the guest arena. */
    const uint32_t this_p = (self && mp_ok(self, 4u)) ? self : 0u;
    s_ch_entered[slot]++;
    ch_note_this(this_p);
    fprintf(stderr, "[ch#] fn=0x%08x name=%s tick=%llu sp=0x%08x this=0x%08x ret=0x%08x\n",
            addr, BS_CH_NAME[slot], tick, sp, this_p, ret);
    /* Arm-1 funnel accounting + the modal tick (LoadSwfMovie for the modal movie). */
    if (addr == 0x005d5e60u) s_ch_funnel_calls++;
    /* ---- The cert window, properly closed. ----------------------------------
     * Earlier rounds opened on ANY LoadMovie entry and never closed, so a throw
     * tens of ticks later still read as "during the cert load". Now:
     *   open  : on a LoadMovie entry while a window is not already open
     *   close : at the FIRST later observed entry whose sp >= the open entry's sp
     *           (i.e. control returned to or above the LoadMovie frame), or when the
     *           return address matches the open entry's return address.
     * The outcome is STICKY: once this window is decided (THREW or NO-THROW) a later
     * throw can never overwrite it -- only ONE window per run is scored.
     * `during=` names the exact entry (tick + this + sp), so a stale SP cannot be
     * reused to attribute a later throw. */
    const unsigned long tid = (unsigned long)pthread_self();
    if (s_ch_cert_window_done) {
        /* scored already; nothing to open or close */
    } else if (s_ch_cert_open) {
        if (tid != s_ch_cert_tid) {
            /* another guest thread: cannot close, cannot be scored */
            fprintf(stderr,
                    "[ch#] cert-window ignore tid=0x%lx (window tid=0x%lx) fn=0x%08x tick=%llu sp=0x%08x\n",
                    tid, s_ch_cert_tid, addr, tick, sp);
        } else {
            const int returned = (sp >= s_ch_cert_sp) || (ret == s_ch_cert_ret && ret != 0u);
            if (returned) {
                s_ch_cert_open = 0;
                /* The window is SUPPORTING EVIDENCE ONLY: it no longer sets cert=. */
                s_ch_cert_window_done = 1;
                fprintf(stderr,
                        "[ch#] cert-window close tid=0x%lx tick=%llu entry_tick=%llu "
                        "entry_sp=0x%08x entry_this=0x%08x threw=%d verdict=%s\n",
                        tid, tick, s_ch_cert_tick, s_ch_cert_sp, s_ch_cert_this,
                        s_ch_cert_threw, "supporting-only");
            }
        }
    } else if (addr == 0x005ca20cu) {
        s_ch_cert_open = 1;
        s_ch_cert_sp = sp;
        s_ch_cert_ret = ret;
        s_ch_cert_tick = tick;
        s_ch_cert_this = this_p;
        s_ch_cert_tid = tid;
        fprintf(stderr,
                "[ch#] cert-window open tid=0x%lx tick=%llu sp=0x%08x ret=0x%08x this=0x%08x\n",
                tid, tick, sp, ret, this_p);
    }
    /* The modal is the LoadSwfMovie issued from LoadMovie (ret 0x005ca3f7). Record EVERY
     * such entry: on a normal boot one lands at tick 0 and, when the finalisation is
     * deferred, a second lands after it. Reporting only the first hid the second. */
    if (addr == 0x005c9c5cu && ret == 0x005ca3f7u) {
        if (s_ch_nmodal < 8) s_ch_modal_ticks[s_ch_nmodal++] = tick;
        fprintf(stderr, "[ch#] modal tick=%llu n=%d\n", tick, s_ch_nmodal);
    }
    fflush(stderr);
}

/* The cert call's return address. A throw is INSIDE the cert call iff this address
 * appears in its EBP chain on the same tick as the cert entry. */
#define BS_CH_CERT_RET 0x005d5ecdu
#define BS_CH_MAXFRAMES 8u

/* Walk the guest EBP chain from the throwing frame. A frame is [ebp] = saved ebp,
 * [ebp+4] = return address; stop when ebp stops increasing, leaves the arena, or
 * would loop. Returns the number of frames written; *truncated set when the chain
 * ended for a reason other than a clean return to the outermost frame. */
static int ch_walk_frames(uint32_t ebp, uint32_t* rets, int* truncated) {
    int n = 0;
    *truncated = 0;
    uint32_t prev = 0u;
    while (n < (int)BS_CH_MAXFRAMES) {
        if (!ebp || (ebp & 3u) || !mp_ok(ebp, 8u)) { *truncated = 1; break; }
        if (prev && ebp <= prev) { *truncated = 1; break; }
        const uint32_t next = MEM32(ebp);
        const uint32_t ret = MEM32(ebp + 4u);
        rets[n++] = ret;
        if (!ret) { *truncated = 1; break; }
        prev = ebp;
        ebp = next;
    }
    return n;
}


/* ---- Task 3 (frontend bring-up): unpack the throw, prove/falsify the recursion,
 * name the modal raiser. Extends the BS_CHAIN throw hook; no new knob. ------------
 * ___cxa_throw is Itanium i386: arg0=[esp+4] (thrown object), arg1=[esp+8]
 * (std::type_info*), arg2=[esp+0xC]. type_info = { vtable +0x00, __type_name +0x04 }.
 * Decode the TYPE NAME FIRST, then the payload by shape. Never guess a slot. */
static int s_th_done = 0;
static int s_th_lswf_depth = 0;

/* macOS i386 wchar_t is 4 bytes, so appThrowf's TCHAR[4096] is UTF-32LE.
 * This is the encoding Task 3 never tried: ASCII stops at the first zero byte
 * and UTF-16LE reads half-units, which is why the message looked like one char. */
static void th_read_u32(uint32_t va, char* out, size_t cap) {
    out[0] = '\0';
    if (!va) return;
    size_t n = 0u;
    for (size_t k = 0u; k + 1u < cap && k < 200u; ++k) {
        const uint32_t at = va + (uint32_t)k * 4u;
        if (!mp_ok(at, 4u)) break;
        const uint32_t ch = MEM32(at);
        if (!ch) break;
        if (ch >= 0x20u && ch < 0x7fu) out[n++] = (char)ch;
        else out[n++] = '?';
    }
    out[n] = '\0';
}
static unsigned long long s_th_lswf_entries = 0ull;
static unsigned long long s_th_modal_seen = 0ull;

/* Read a C string out of guest memory, escaping non-printables. */
static int th_read_cstr(uint32_t va, char* out, size_t cap) {
    out[0] = '\0';
    if (!va) return 0;
    size_t n = 0u;
    for (size_t k = 0u; k + 1u < cap && k < 200u; ++k) {
        if (!mp_ok(va + (uint32_t)k, 1u)) break;
        const unsigned ch = (unsigned)MEM8(va + (uint32_t)k);
        if (!ch) break;
        if (ch >= 0x20u && ch < 0x7fu) out[n++] = (char)ch;
        else if (ch == '\n') { out[n++] = '\\'; out[n++] = 'n'; }
        else { n += (size_t)snprintf(out + n, cap - n, "\\x%02x", ch); }
    }
    out[n] = '\0';
    return n != 0u;
}

/* tchar buffer -> printable, honouring a wide flag. */
static void th_read_tstr(uint32_t va, int wide, char* out, size_t cap) {
    out[0] = '\0';
    if (!va) return;
    size_t n = 0u;
    for (size_t k = 0u; k + 1u < cap && k < 200u; ++k) {
        const uint32_t at = va + (uint32_t)k * (wide ? 2u : 1u);
        if (!mp_ok(at, wide ? 2u : 1u)) break;
        const unsigned ch = wide ? (unsigned)MEM16(at) : (unsigned)MEM8(at);
        if (!ch) break;
        if (ch >= 0x20u && ch < 0x7fu) out[n++] = (char)ch;
        else { n += (size_t)snprintf(out + n, cap - n, "\\x%02x", ch & 0xffu); }
    }
    out[n] = '\0';
}


/* Decode a candidate buffer BOTH ways and keep the longest printable run.
 * ASCII stops at the first NUL; UTF-16LE reads 16-bit units and stops at 0x0000.
 * Returns the winning printable length; updates best/via when it is longer. */
/* Count only PLAIN printable characters: escaped bytes inflate a raw-bytes dump and
 * would otherwise win the length contest against a real message. */
static int th_printable_run(const char* s) {
    int n = 0;
    for (const char* p = s; *p; ++p) {
        if (*p == '\\') break;           /* first escape ends the printable run */
        ++n;
    }
    return n;
}

static void th_candidate(uint32_t va, const char* via, char* best, int* best_len,
                         const char** best_via) {
    if (!va) return;
    char a[256], w[256], u[256];
    th_read_tstr(va, 0, a, sizeof(a));   /* ASCII / UTF-8 */
    th_read_tstr(va, 1, w, sizeof(w));   /* UTF-16LE */
    th_read_u32(va, u, sizeof(u));       /* UTF-32LE -- macOS i386 TCHAR */
    const int la = th_printable_run(a), lw = th_printable_run(w);
    const int lu = th_printable_run(u);
    for (int pass = 0; pass < 3; ++pass) {
        const char* cand = pass == 0 ? a : (pass == 1 ? w : u);
        const int len = pass == 0 ? la : (pass == 1 ? lw : lu);
        if (len >= 4 && len > *best_len) {
            *best_len = len;
            snprintf(best, 256, "%s", cand);
            *best_via = via;
        }
    }
}

/* ---- Task 3 fix round 3: two instruments that do not need the exception --------
 * A. The failing asset: FSOpenFork (0x013ef8dc) is how the engine opens packages.
 *    Keep a ring of the last few opens seen at the guest call, with tick, so a throw
 *    can be printed with the opens that immediately preceded it.
 * B. The modal's raiser: _SteamRemoteStorage (0x013ec906), logged with caller. */
#define BS_THRING 5
static char s_th_ring_path[BS_THRING][160];
static unsigned long long s_th_ring_tick[BS_THRING];
static int s_th_ring_n = 0, s_th_ring_pos = 0;
static unsigned long long s_th_steam_calls = 0ull;
static unsigned long long s_th_steam_first_tick = 0ull;

static void th_note_open(uint32_t name_vma, uint32_t name_len) {
    char p[160]; p[0] = '\0';
    if (!name_vma) return;
    size_t n = 0u;
    for (size_t k = 0u; k < name_len && k + 1u < sizeof(p); ++k) {
        if (!mp_ok(name_vma + (uint32_t)k, 1u)) break;
        const unsigned ch = (unsigned)MEM8(name_vma + (uint32_t)k);
        if (!ch) break;
        p[n++] = (ch >= 0x20u && ch < 0x7fu) ? (char)ch : '?';
    }
    p[n] = '\0';
    if (!p[0]) return;
    /* keep only the tail: the file name is what identifies the asset */
    const char* base = strrchr(p, '/');
    snprintf(s_th_ring_path[s_th_ring_pos], sizeof(s_th_ring_path[0]), "%s", base ? base + 1 : p);
    s_th_ring_tick[s_th_ring_pos] = (unsigned long long)g_bs_tick_count;
    s_th_ring_pos = (s_th_ring_pos + 1) % BS_THRING;
    if (s_th_ring_n < BS_THRING) s_th_ring_n++;
}

/* UNUSABLE as a path list: FSOpenFork's arg0 is an FSRef structure, not a C string,
 * so the ring records structure bytes ("FRSF..."). The authoritative open/miss record
 * is the shim's own [fs] / [fs-miss] lines. This line is kept only so the ring's
 * failure is visible rather than silently dropped. */
static void th_dump_ring(const char* why) {
    fprintf(stderr, "[th#] opens-before %s n=%d unusable=FSRef-not-cstring (see [fs]/[fs-miss])\n",
            why, s_th_ring_n);
    fflush(stderr);
}

/* ---- Task 5 (frontend bring-up): the port's exception model ---------------------
 * One decisive question before anything else: does this port unwind at all? The
 * answer decides whether binding the type_info slots could ever help. A bound
 * typeinfo cannot restore a catch that no unwinder can perform. */
static unsigned long long s_eh_personality_calls = 0ull;
static unsigned long long s_eh_throws = 0ull;
static unsigned long long s_eh_throw_returns = 0ull;
static uint32_t s_eh_last_throw_ret = 0u;
static void th_decode_throw(uint32_t esp) {
    const uint32_t a0 = mp_ok(esp + 4u, 4u) ? MEM32(esp + 4u) : 0u;
    const uint32_t a1 = mp_ok(esp + 8u, 4u) ? MEM32(esp + 8u) : 0u;
    const uint32_t a2 = mp_ok(esp + 12u, 4u) ? MEM32(esp + 12u) : 0u;
    char type[128], str[256];
    type[0] = '\0'; str[0] = '\0';
    const uint32_t name_va = (a1 && mp_ok(a1 + 4u, 4u)) ? MEM32(a1 + 4u) : 0u;
    if (!th_read_cstr(name_va, type, sizeof(type))) {
        snprintf(type, sizeof(type), "unreadable");
    }
    if (strcmp(type, "unreadable") == 0) {
        /* arg1 is the type_info GLOBAL (0x1a3dc18 / 0x1a3dc14 at the two guest call
         * sites) and it is NULL because lazy binding never ran in this port. Decode
         * arg0 as a CANDIDATE instead -- never call it a type name. */
        /* TCHAR is wchar_t (2 bytes) on Mac i386, so a message buffer is usually
         * UTF-16LE. Decoding it as ASCII yields one character and then a NUL -- which
         * is precisely how a full message can look like `"C"`. Decode BOTH ways, at
         * BOTH one-level shifts (the thrown type is unknown while type_info is NULL),
         * and report the longest printable run as the message. */
        char best[256]; best[0] = '\0';
        int best_len = 0;
        const char* best_via = "none";
        th_candidate((a0 && mp_ok(a0, 4u)) ? MEM32(a0) : 0u, "*(arg0)",
                     best, &best_len, &best_via);
        th_candidate(a0, "arg0+0", best, &best_len, &best_via);
        if (best_len >= 4) {
            /* All three decodings printed WITH their printable counts, so the choice of
             * UTF-32 is visible in the log and not only in the prose. */
            char a2[256], w2[256], u2[256];
            th_read_tstr(a0, 0, a2, sizeof(a2));
            th_read_tstr(a0, 1, w2, sizeof(w2));
            th_read_u32(a0, u2, sizeof(u2));
            snprintf(str, sizeof(str),
                     "\"%s\" via=%s printable=%d | str_ascii=\"%s\"(printable=%d)"
                     " str_u16=\"%s\"(printable=%d) str_u32=\"%s\"(printable=%d)",
                     best, best_via, best_len,
                     a2, th_printable_run(a2), w2, th_printable_run(w2),
                     u2, th_printable_run(u2));
        } else {
            snprintf(str, sizeof(str), "<no message> raw arg0=0x%08x bytes=%02x%02x%02x%02x%02x%02x%02x%02x",
                     a0,
                     mp_ok(a0, 8u) ? MEM8(a0) : 0u, mp_ok(a0, 8u) ? MEM8(a0 + 1u) : 0u,
                     mp_ok(a0, 8u) ? MEM8(a0 + 2u) : 0u, mp_ok(a0, 8u) ? MEM8(a0 + 3u) : 0u,
                     mp_ok(a0, 8u) ? MEM8(a0 + 4u) : 0u, mp_ok(a0, 8u) ? MEM8(a0 + 5u) : 0u,
                     mp_ok(a0, 8u) ? MEM8(a0 + 6u) : 0u, mp_ok(a0, 8u) ? MEM8(a0 + 7u) : 0u);
        }
    } else if (type[0] == 'P' && (type[1] == 'K' || type[1] == 'V' || type[1] == 'A')) {
        /* pointer holder: the object is MEM32(arg0) */
        const uint32_t buf = (a0 && mp_ok(a0, 4u)) ? MEM32(a0) : 0u;
        th_read_tstr(buf, type[2] == 't' || type[2] == 'w', str, sizeof(str));
    } else if (strstr(type, "FString")) {
        const uint32_t buf = (a0 && mp_ok(a0, 8u)) ? MEM32(a0) : 0u;
        const uint32_t cnt = (a0 && mp_ok(a0 + 4u, 4u)) ? MEM32(a0 + 4u) : 0u;
        int wide = 0;
        if (buf && mp_ok(buf, 4u)) wide = (MEM8(buf) == 0u && MEM8(buf + 1u) != 0u);
        th_read_tstr(buf, wide, str, sizeof(str));
        if (!str[0]) snprintf(str, sizeof(str), "(FString buf=0x%08x num=%u)", buf, cnt);
    } else if (strcmp(type, "i") == 0) {
        snprintf(str, sizeof(str), "int=%d msg=GErrorHist(unread)", (int)a0);
    } else {
        snprintf(str, sizeof(str), "hex=%02x%02x%02x%02x%02x%02x%02x%02x",
                 a0 && mp_ok(a0, 16u) ? MEM8(a0) : 0u, a0 && mp_ok(a0, 16u) ? MEM8(a0 + 1u) : 0u,
                 a0 && mp_ok(a0, 16u) ? MEM8(a0 + 2u) : 0u, a0 && mp_ok(a0, 16u) ? MEM8(a0 + 3u) : 0u,
                 a0 && mp_ok(a0, 16u) ? MEM8(a0 + 4u) : 0u, a0 && mp_ok(a0, 16u) ? MEM8(a0 + 5u) : 0u,
                 a0 && mp_ok(a0, 16u) ? MEM8(a0 + 6u) : 0u, a0 && mp_ok(a0, 16u) ? MEM8(a0 + 7u) : 0u);
    }
    fprintf(stderr, "[th#] throw tick=%llu type=%s dest=0x%08x a0=0x%08x a1=0x%08x a2=0x%08x str=\"%s\"\n",
            (unsigned long long)g_bs_tick_count, type, a2, a0, a1, a2, str);
    fflush(stderr);
}
static void ch_throw_hook(uint32_t site, uint32_t ebp) {
    const unsigned long tid = (unsigned long)pthread_self();
    const unsigned long long tick = (unsigned long long)g_bs_tick_count;
    uint32_t rets[BS_CH_MAXFRAMES];
    int truncated = 0;
    const int nf = ch_walk_frames(ebp, rets, &truncated);
    /* A closed window's sp is meaningless for this throw: say so rather than reuse it. */
    const int same_tid = s_ch_cert_open && (tid == s_ch_cert_tid);
    char during[24];
    if (s_ch_cert_open) snprintf(during, sizeof(during), "0x%08x", s_ch_cert_sp);
    else snprintf(during, sizeof(during), "stale");
    fprintf(stderr, "[ch#] throw site=0x%08x tick=%llu esp=0x%08x tid=0x%lx during=%s "
            "cert_open=%d same_tid=%d frames=%d truncated=%d",
            site, tick, ebp, tid, during, s_ch_cert_open, same_tid, nf, truncated);
    for (int i = 0; i < nf; ++i)
        fprintf(stderr, " frame#%d ret=0x%08x", i, rets[i]);
    fprintf(stderr, "\n");
    /* THE VERDICT COMES FROM THE CHAIN, not from the window: a throw is inside the
     * cert call iff 0x005d5ecd appears in its chain, on the same tick as the entry. */
    if (tick == s_ch_cert_tick) {
        /* GUARD: a truncated/unwalkable chain can never support NO-THROW -- absence of
         * our return address in a chain we could not fully read proves nothing. */
        if (truncated) s_ch_cert_unwalkable = 1;
        for (int i = 0; i < nf; ++i) {
            if (rets[i] == BS_CH_CERT_RET) { s_ch_cert_threw = 1; break; }
        }
        if (!truncated) s_ch_cert_chain_seen = 1;   /* a fully-walked tick-0 throw */
    }
    fflush(stderr);
}


/* Task 2: emit the chain verdict when the run ends (the SIGALRM that ends every arm).
 * Chained in front of whatever handler is installed, so no existing summariser is
 * displaced. Async-signal-safe: ch_verdict only uses fprintf+fflush on stderr. */

static void ch_verdict(void) {
    fprintf(stderr,
            "[ch#] chain funnel_calls=%llu distinct_this=%d cert=%s modal_tick=%llu lists=not-measured\n",
            s_ch_funnel_calls, s_ch_nthis,
            s_ch_cert_threw ? "THREW(inside-cert-LoadMovie)"
              : (s_ch_cert_unwalkable || !s_ch_cert_chain_seen) ? "UNKNOWN"
              : "NO-THROW",
            s_ch_nmodal ? s_ch_modal_ticks[s_ch_nmodal - 1] : 0ull);
    fprintf(stderr, "[ch#] modal list n=%d ticks=", s_ch_nmodal);
    for (int i = 0; i < s_ch_nmodal; ++i) fprintf(stderr, "%llu%s",
            s_ch_modal_ticks[i], i + 1 < s_ch_nmodal ? "," : "");
    fprintf(stderr, "\n");
    fflush(stderr);
}

/* Task 5 Step 3: the ladder. OpenMovies/RenderTextures counts and the cert def,
 * then advance/draw deltas over 60 ticks. Inert unless BS_CHAIN is on. */
/* Task 5 Step 3: the ladder. The engine pointer is NOT guessed: it is taken from the
 * movie object the LoadSwfMovie call actually returned, so every number is about a
 * live object. advance/draw are reported as deltas over the sampled window. */
static uint32_t s_fe_cert_def = 0u;
static int s_fe_done2 = 0;
static unsigned long long s_fe_adv0 = 0ull, s_fe_draw0 = 0ull;


/* Task 5: the required model verdict. Emitted at end of run (same alarm path as the
 * chain verdict) so it always reports, and derived from what actually happened:
 *   throws   = ___cxa_throw entries seen
 *   caught   = throws followed by an [eh-catch] recovery on the same thread
 * THROW-RETURNS would mean a throw whose caller resumed without a catch frame;
 * NO-UNWINDER would mean no throw ever left ___cxa_throw. Neither was observed, so
 * the verdict is UNWINDING *for the paths measured* -- not a claim about all paths. */
static unsigned long long s_eh_catches = 0ull;
static int s_eh_verdict_done = 0;

static void eh_emit_model(void) {
    if (!s_eh_on || s_eh_verdict_done) return;
    s_eh_verdict_done = 1;
    const char* model = (s_eh_throws == 0ull) ? "NO-UNWINDER"
                      : (s_eh_catches > 0ull) ? "UNWINDING" : "THROW-RETURNS";
    fprintf(stderr, "[eh#] model=%s personality=%llu throws=%llu caught=%llu\n",
            model, s_eh_personality_calls, s_eh_throws, s_eh_catches);
    fflush(stderr);
}

/* ---- Task 2 (gfx-movie-list): calibrate open_movies against the visible modal ----
 * Task 1 proved pDef=+0x30, pView=+0x34 on the movie, and open_movies=+0x334 on the
 * engine (loader only, not corroborated by the tick). This control is what validates
 * +0x334: if the modal movie is in that array, the offset is real.
 *
 * R4: pUMovie is UNKNOWN, so elements are identified by reading [elem+0x30] (pDef) and
 * looking it up in a def->name map built from the movie-loader return lines the engine
 * already prints. The control is therefore independent of pUMovie.
 * Silent unless BS_GFX=1. */
static int s_gfx_done = 0;
static int s_gfx_t1 = 0, s_gfx_t10 = 0, s_gfx_t60 = 0;
static uint32_t s_gfx_engine = 0u;
static uint32_t s_gfx_tick_engine = 0u;
static int s_gfx_cmp_done = 0;
static uint32_t s_gfx_pending_name_def = 0u;
static char s_gfx_pending_name[72];
static int s_gfx_pending_def_now = 0;

#define BS_GFX_MAXMAP 32
static uint32_t s_gfx_def[BS_GFX_MAXMAP];
static char     s_gfx_name[BS_GFX_MAXMAP][72];
static int      s_gfx_mapn = 0;

static void gfx_map_add(uint32_t def, const char* name) {
    if (!def || !name || !name[0]) return;
    for (int i = 0; i < s_gfx_mapn; ++i)
        if (s_gfx_def[i] == def) return;
    if (s_gfx_mapn >= BS_GFX_MAXMAP) return;
    s_gfx_def[s_gfx_mapn] = def;
    snprintf(s_gfx_name[s_gfx_mapn], sizeof(s_gfx_name[0]), "%s", name);
    s_gfx_mapn++;
}

static const char* gfx_map_lookup(uint32_t def) {
    for (int i = 0; i < s_gfx_mapn; ++i)
        if (s_gfx_def[i] == def) return s_gfx_name[i];
    return NULL;
}

/* The control: walk [engine+0x334] and identify elements by pDef (+0x30). */
/* The engine's own command line: FCommandLine::Set (0x0067caaa) receives it as its
 * second stack argument, so this reads the string the ENGINE is about to parse --
 * not our buffer. Gated on BS_GFX so it costs nothing in other arms. */
static void gfx_argv_probe(X86Cpu* cpu, uint32_t target_vma) {
    if (target_vma != 0x0067caaau) return;
    const uint32_t p = mp_ok(cpu->esp + 8u, 4u) ? MEM32(cpu->esp + 8u) : 0u;
    char buf[256]; buf[0] = '\0';
    if (p) th_read_u32(p, buf, sizeof(buf));
    fprintf(stderr, "[argv#] engine_cmdline=\"%s\" via=FCommandLine::Set ptr=0x%08x tick=%llu\n",
            buf, p, (unsigned long long)g_bs_tick_count);
    fflush(stderr);
}


/* Task B: is each list-A movie's view actually ADVANCING?
 * The census shows two movies (CertUtilityScreen_Dec01_Data, XMouseCursor_Oct22); the
 * dialog on screen must be drawn by one of them or by something that is not GFx at all.
 * Per element: fUpdate (+0x44), flags (+0x4c/+0x50/+0x54), LastTime (+0x38, float), and
 * COUNTERS of calls into pView (+0x34) vtable slot +0x98 and pUMovie (+0x58) slot +0xe8,
 * each filtered by this so a shared vtable cannot inflate the wrong movie's count. */
static unsigned long long s_pv_adv[8];      /* per list index: pView +0x98 calls */
static unsigned long long s_pv_hnd[8];      /* per list index: pUMovie +0xe8 calls */
static uint32_t s_pv_view[8];               /* the pView each index is filtering on */
static uint32_t s_pv_umovie[8];             /* the pUMovie each index is filtering on */
static int s_pv_n = 0;
static int s_pv_done[3] = {0,0,0};

static void pv_sample_views(void);

static void pv_build_index(void) {
    const uint32_t eng = s_gfx_engine;
    s_pv_n = 0;
    if (!eng || !mp_ok(eng + 0x124u, 12u)) return;
    const uint32_t data = gw2_word(eng + 0x124u);
    const uint32_t num  = gw2_word(eng + 0x128u);
    if (!data || num > 8u) return;
    for (uint32_t i = 0u; i < num; ++i) {
        const uint32_t mv = gw2_word(data + i * 4u);
        if (!mv || !mp_ok(mv, 0x5cu)) continue;
        s_pv_view[s_pv_n]   = gw2_word(mv + 0x34u);
        s_pv_umovie[s_pv_n] = gw2_word(mv + 0x58u);
        s_pv_n++;
    }
}


/* LastTime (+0x38) is written by whoever advances the movie, so a changing value is a
 * direct advance observation that does not depend on seeing an indirect call. Sample it
 * every tick and count transitions per element. */
static uint32_t s_pv_last[8];
static void pv_sample_views(void) {
    const uint32_t eng = s_gfx_engine;
    if (!eng || !mp_ok(eng + 0x124u, 12u)) return;
    if (!s_pv_n) pv_build_index();
    const uint32_t data = gw2_word(eng + 0x124u);
    const uint32_t num  = gw2_word(eng + 0x128u);
    for (uint32_t i = 0u; i < num && i < 8u; ++i) {
        const uint32_t mv = gw2_word(data + i * 4u);
        if (!mv || !mp_ok(mv, 0x5cu)) continue;
        const uint32_t lt = gw2_word(mv + 0x38u);
        if (lt != s_pv_last[i]) { s_pv_adv[i]++; s_pv_last[i] = lt; }
    }
}
static void pv_note_view(uint32_t thisp) {
    for (int i = 0; i < s_pv_n; ++i)
        if (s_pv_view[i] && s_pv_view[i] == thisp) { s_pv_adv[i]++; return; }
}
static void pv_note_umovie(uint32_t thisp) {
    for (int i = 0; i < s_pv_n; ++i)
        if (s_pv_umovie[i] && s_pv_umovie[i] == thisp) { s_pv_hnd[i]++; return; }
}

static void pv_report(const char* when) {
    const uint32_t eng = s_gfx_engine;
    if (!eng || !mp_ok(eng + 0x124u, 12u)) return;
    if (!s_pv_n) pv_build_index();
    const uint32_t data = gw2_word(eng + 0x124u);
    const uint32_t num  = gw2_word(eng + 0x128u);
    fprintf(stderr, "[gf#] views when=%s n=%d tick=%llu\n", when, (int)num,
            (unsigned long long)g_bs_tick_count);
    for (uint32_t i = 0u; i < num && i < 8u; ++i) {
        const uint32_t mv = gw2_word(data + i * 4u);
        if (!mv || !mp_ok(mv, 0x5cu)) continue;
        const uint32_t fdata = gw2_word(mv);
        char nm[160]; nm[0] = '\0'; int printable = 0;
        if (fdata) { size_t k = 0u;
            for (; k + 1u < sizeof(nm) && k < 120u; ++k) {
                const uint32_t at = fdata + (uint32_t)k * 4u;
                if (!mp_ok(at, 4u)) break;
                const uint32_t ch = gw2_word(at); if (!ch) break;
                if (ch >= 0x20u && ch < 0x7fu) { nm[k] = (char)ch; printable++; } else nm[k] = '?';
            } nm[k] = '\0'; }
        const uint32_t fupd = gw2_word(mv + 0x44u);
        const uint32_t f4c  = gw2_word(mv + 0x4cu);
        const uint32_t f50  = gw2_word(mv + 0x50u);
        const uint32_t f54  = gw2_word(mv + 0x54u);
        const uint32_t ltb  = gw2_word(mv + 0x38u);
        float lt; memcpy(&lt, &ltb, sizeof(lt));
        if (printable < 4) continue;
        fprintf(stderr, "[gf#] view name=\"%s\" fUpdate=%u flags=%u/%u/%u LastTime=%.3f adv=%llu hnd=%llu\n",
                nm, fupd, f4c, f50, f54, (double)lt,
                s_pv_adv[i], s_pv_hnd[i]);
    }
    fflush(stderr);
}

/* Task B: is the world actually ticking? GWorld holds the live UWorld*. We do not
 * know XWorldInfo's offset, so instead of guessing we SCAN the object for a float
 * that increases monotonically between tick 10 and tick 60 -- that IS TimeSeconds if
 * the world runs, and its absence is the headline if it does not. */
static uint32_t s_wv_buf[0x800];   /* first 8 KB of the UWorld snapshot at tick 10 */
static uint32_t s_wv_world = 0u;
static int s_wv_got10 = 0, s_wv_got60 = 0;

static uint32_t wv_world(void) {
    const uint32_t cell = gw2_word(0x01c55b2cu);   /* GWorld: proven cell */
    return (cell && mp_ok(cell, 0x20u)) ? cell : 0u;
}

static void wv_snapshot(void) {
    s_wv_world = wv_world();
    if (!s_wv_world) { fprintf(stderr, "[wv#] gworld=NULL\n"); fflush(stderr); return; }
    for (size_t i = 0u; i < 0x800u; ++i)
        s_wv_buf[i] = mp_ok(s_wv_world + (uint32_t)i * 4u, 4u) ? gw2_word(s_wv_world + (uint32_t)i * 4u) : 0u;
    char nm[64]; uint32_t idx = 0u, ent = 0u;
    if (!gw2_map_name(s_wv_world, nm, sizeof(nm), &idx, &ent)) nm[0] = '\0';
    fprintf(stderr, "[wv#] tick=%llu world=0x%08x name=\"%s\" snapshot=1\n",
            (unsigned long long)g_bs_tick_count, s_wv_world, nm);
    fflush(stderr);
}

static void wv_compare(void) {
    const uint32_t world = s_wv_world;
    if (!world) { fprintf(stderr, "[wv#] TimeSeconds=NA world=NULL\n"); fflush(stderr); return; }
    char nm[64]; uint32_t idx = 0u, ent = 0u;
    if (!gw2_map_name(world, nm, sizeof(nm), &idx, &ent)) nm[0] = '\0';
    /* Look for a float that GREW between the two samples, treating each bit pattern
     * as a float. Report the best (largest delta) candidate, not the first. */
    int best = -1; float best_t10 = 0.0f, best_t60 = 0.0f, best_d = -1.0f;
    int n_grown = 0;
    for (size_t i = 0u; i < 0x800u; ++i) {
        const uint32_t at = world + (uint32_t)i * 4u;
        if (!mp_ok(at, 4u)) break;
        const uint32_t b10 = s_wv_buf[i], b60 = gw2_word(at);
        float f10, f60; memcpy(&f10, &b10, 4); memcpy(&f60, &b60, 4);
        if (!(f10 > -1e9f && f10 < 1e9f)) continue;
        if (!(f60 > -1e9f && f60 < 1e9f)) continue;
        if (f60 > f10 && f10 >= 0.0f) {
            n_grown++;
            if (f60 - f10 > best_d) { best_d = f60 - f10; best = (int)i; best_t10 = f10; best_t60 = f60; }
        }
    }
    fprintf(stderr, "[wv#] tick=%llu world=0x%08x name=\"%s\" grown_floats=%d\n",
            (unsigned long long)g_bs_tick_count, world, nm, n_grown);
    if (best >= 0)
        fprintf(stderr, "[wv#] TimeSeconds t10=%.4f t60=%.4f delta=%.4f off=0x%x advancing=%d\n",
                (double)best_t10, (double)best_t60, (double)best_d, best * 4, best_t60 > best_t10 ? 1 : 0);
    else
        fprintf(stderr, "[wv#] TimeSeconds t10=NA t60=NA no_float_grew=1 advancing=0\n");
    fflush(stderr);
}

/* Part 1: is the viewport client a BSI class (XGameViewportClient) or the base
 * GameViewportClient? The base means Engine.GameViewportClientClassName never loaded and
 * every BSI viewport override (screen manager, UI, input) is absent.
 * NOTE: 0x01c543e0 is NOT GEngine -- that cell holds string data. The engine pointer is
 * captured at UGameEngine::Tick 0x00b0f6ee from its this. */
static uint32_t s_vp_engine = 0u;
static uint64_t s_vp_counts[4];
static void vp2_name_at(uint32_t obj, char* out, size_t cap);
static uint32_t s_vp_mgr[3];
static int s_vp_mgr_n = 0;
static int s_vp_got = 0;


static void vp_report(void) {
    const uint32_t eng = s_vp_engine;
    char vpc_name[64]; vpc_name[0] = '\0';
    uint32_t vpc = 0u;
    if (eng && mp_ok(eng + 0x2a4u, 4u)) vpc = gw2_word(eng + 0x2a4u);
    uint32_t idx = 0u, ent = 0u;
    /* Class is at UObject+0x0c; its OWN name is the class name. */
    char cls_name[64]; cls_name[0] = '\0';
    uint32_t cls = 0u;
    if (vpc && mp_ok(vpc + 0x0cu, 4u)) {
        cls = gw2_word(vpc + 0x0cu);
        if (cls) { vp2_name_at(cls, cls_name, sizeof(cls_name));
                   vp2_name_at(cls, vpc_name, sizeof(vpc_name)); }
    }
    uint32_t lp = 0u, actor = 0u;
    char actor_name[64]; actor_name[0] = '\0';
    char actor_cls[64]; actor_cls[0] = '\0';
    if (eng && mp_ok(eng + 0x1b0u, 8u)) {
        lp = gw2_word(eng + 0x1b0u);
        if (lp && mp_ok(lp + 0x2cu, 4u)) {
            actor = gw2_word(lp + 0x2cu);
            if (actor) {
                gw2_map_name(actor, actor_name, sizeof(actor_name), &idx, &ent);
                if (mp_ok(actor + 0x24u, 4u)) {
                    const uint32_t ac = gw2_word(actor + 0x24u);
                    if (ac) gw2_map_name(ac, actor_cls, sizeof(actor_cls), &idx, &ent);
                }
            }
        }
    }
    fprintf(stderr, "[vp#] viewport_obj=0x%08x class=0x%08x class_name=\"%s\"\n",
            vpc, cls, cls_name);
    fprintf(stderr, "[vp#] viewport=%s sitemgr_live=%llu sitemgr_cdo=%llu lp=0x%08x actor=0x%08x actor_cls=%s\n",
            cls_name[0] ? cls_name : "?",
            (unsigned long long)s_vp_counts[1], (unsigned long long)s_vp_counts[2],
            lp, actor, actor_cls);
    /* the three ScreenManager instances recorded at construction */
    for (int i = 0; i < 3; ++i) {
        const uint32_t m = s_vp_mgr[i];
        if (!m) continue;
        char mn[64]; mn[0] = '\0';
        uint32_t mcls = mp_ok(m + 0x0cu, 4u) ? gw2_word(m + 0x0cu) : 0u;
        vp2_name_at(mcls, mn, sizeof(mn));
        /* a screen stack would be a TArray; report the first {Data,Num,Max} triple found */
        uint32_t found = 0u, fo = 0u, fn2 = 0u;
        for (uint32_t off = 0x40u; off + 12u <= 0x400u; off += 4u) {
            if (!mp_ok(m + off, 12u)) break;
            const uint32_t dd = gw2_word(m + off), nn = gw2_word(m + off + 4u), mx = gw2_word(m + off + 8u);
            if (dd && nn == 0u && mx >= 1u && mx <= 64u) { found = dd; fo = off; fn2 = nn; break; }
        }
        fprintf(stderr, "[vp#] sitemgr[%d] this=0x%08x class=\"%s\" stack_off=0x%x data=0x%08x num=%u\n",
                i, m, mn, fo, found, fn2);
    }
    for (int i = 0; i < s_vp_mgr_n; ++i) {
        const uint32_t m = s_vp_mgr[i];
        if (!m || !mp_ok(m, 4u)) continue;
        const uint32_t vt = gw2_word(m);
        fprintf(stderr, "[vt#] inst=0x%08x vtable=0x%08x\n", m, vt);
        for (uint32_t s = 0u; s < 64u; ++s) {
            if (!mp_ok(vt + s * 4u, 4u)) break;
            const uint32_t tgt = gw2_word(vt + s * 4u);
            if (!tgt) continue;
            fprintf(stderr, "[vt#] inst=0x%08x slot=0x%02x addr=0x%08x\n", m, s * 4u, tgt);
        }
    }
    fprintf(stderr, "[vp#] bDisableWorldRendering=NA (field offset not located)\n");
    fflush(stderr);
}

/* Fix 1: a real CLASS name. gw2_map_name walks to the outermost package, which is why
 * the viewport readback said "XCore". The class is at UObject+0x0c and its FName is read
 * by trying BOTH candidate offsets (+0x18 as this codebase already uses, +0x10 as the
 * task states) and printing whichever resolves to a plausible name -- verified live
 * rather than assumed. */
static void vp2_name_at(uint32_t obj, char* out, size_t cap) {
    uint32_t idx = 0u, ent = 0u;
    out[0] = '\0';
    if (!obj) return;
    if (!gw2_map_name(obj, out, cap, &idx, &ent) || !out[0]) {
        const uint32_t t = gw2_word(0x01c3ccf0u);
        const uint32_t f = (t && mp_ok(obj + 0x10u, 4u)) ? gw2_word(obj + 0x10u) : 0u;
        const uint32_t i2 = f & 0x000FFFFFu;
        if (t && i2) {
            const uint32_t slot = t + i2 * 4u;
            if (mp_ok(slot, 4u)) {
                const uint32_t e2 = gw2_word(slot);
                if (e2 && mp_ok(e2, 0x14u)) {
                    const int wide = (MEM8(e2 + 8u) & 1u) != 0;
                    size_t n = 0u;
                    for (; n + 1u < cap && n < 48u; ++n) {
                        const uint32_t at = e2 + 0x10u + (uint32_t)n * (wide ? 2u : 1u);
                        if (!mp_ok(at, wide ? 2u : 1u)) break;
                        const uint32_t ch = wide ? MEM16(at) : MEM8(at);
                        if (!ch) break;
                        out[n] = (ch < 0x80u) ? (char)ch : '?';
                    }
                    out[n] = '\0';
                }
            }
        }
    }
}

/* Round 3, part 2: symbolicate each ScreenManager vtable. [this] is the vtable pointer;
 * the constructor-written base is UXScreenManager's own, so a slot whose target differs
 * from the base is an OVERRIDE. */
static int s_vt_on = 0;
static void vp_note(int what) {
    if (what >= 0 && what < 4) __atomic_fetch_add(&s_vp_counts[what], 1ull, __ATOMIC_RELAXED);
}

/* Round 4: is the screen-flow queue drain (FUN_01134e64) ever called, and is its
 * TArray<UXScreenFlow*> PendingFlows ({Data +0x20, Num +0x24}) ever non-empty?
 * A plain call-level hook is enough: it is an ordinary function. */
static uint64_t s_q_drain_calls = 0ull;
static uint32_t s_q_drain_this = 0u;
static int s_q_t1 = 0, s_q_t10 = 0, s_q_t60 = 0;

static void q_note_drain(X86Cpu* cpu) {
    const uint32_t thisp = mp_ok(cpu->esp + 4u, 4u) ? MEM32(cpu->esp + 4u) : 0u;
    /* The drainer uses +0x1924/+0x1928, not +0x20/+0x24 (measured at 0x1134e70/0x1134e79). */
    const uint32_t data  = (thisp && mp_ok(thisp + 0x1924u, 8u)) ? gw2_word(thisp + 0x1924u) : 0u;
    const uint32_t num   = (thisp && mp_ok(thisp + 0x1924u, 8u)) ? gw2_word(thisp + 0x1928u) : 0u;
    if (!s_q_drain_this && thisp) s_q_drain_this = thisp;
    __atomic_fetch_add(&s_q_drain_calls, 1ull, __ATOMIC_RELAXED);
    fprintf(stderr, "[q#] drain this=0x%08x num=0x%08x data=0x%08x tick=%llu\n",
            thisp, num, data, (unsigned long long)g_bs_tick_count);
    fflush(stderr);
}


/* Independent readback: scan the three live UXScreenManager instances (bounded) for a
 * non-empty TArray anywhere in the first 0x2000 bytes. This catches a queue held on any
 * object, not just the drainer's this. Cap: 3 objects x 0x2000 bytes = 24 KB scanned. */
static void q_scan_managers(void) {
    int scanned = 0, nonempty = 0;
    for (int i = 0; i < s_vp_mgr_n && i < 3; ++i) {
        const uint32_t m = s_vp_mgr[i];
        if (!m) continue;
        scanned++;
        for (uint32_t off = 0x0u; off + 12u <= 0x2000u; off += 4u) {
            if (!mp_ok(m + off, 12u)) break;
            const uint32_t d = gw2_word(m + off);
            const uint32_t n = gw2_word(m + off + 4u);
            const uint32_t x = gw2_word(m + off + 8u);
            if (n > 0u && n < 64u && x >= n && x <= 256u && d && mp_ok(d, 4u) && gw2_word(d)) {
                nonempty++;
                fprintf(stderr, "[q#] cand mgr=0x%08x off=0x%x data=0x%08x num=%u max=%u\n",
                        m, off, d, n, x);
            }
        }
    }
    fprintf(stderr, "[q#] scan objects=%d bytes_each=0x2000 nonempty_candidates=%d\n", scanned, nonempty);
    fflush(stderr);
}
static void q_sample(const char* when) {
    const uint32_t t = s_q_drain_this;
    if (!t) { fprintf(stderr, "[q#] sample=%s this=NULL\n", when); fflush(stderr); return; }
    const uint32_t data = mp_ok(t + 0x1924u, 8u) ? gw2_word(t + 0x1924u) : 0u;
    const uint32_t num  = mp_ok(t + 0x1924u, 8u) ? gw2_word(t + 0x1928u) : 0u;
    const uint32_t mx   = mp_ok(t + 0x1924u, 12u) ? gw2_word(t + 0x192cu) : 0u;
    fprintf(stderr, "[q#] sample=%s tick=%llu this=0x%08x data=0x%08x num=%u max=%u\n",
            when, (unsigned long long)g_bs_tick_count, t, data, num, mx);
    fflush(stderr);
}

/* Is there a live AXPlayerController among the level's actors? FUN_011d180c iterates
 * FPlayerControllerIteratorServerOnly<AXPlayerController> and
 * UXScreenFlowNode::OnActivate takes an AXPlayerController&, so if LoadMap never spawned
 * one, neither can ever run -- which would explain every negative so far.
 * Every offset below is one this session already proved. */
static int s_ac_done = 0;

/* Resolve an object's OWN name: FName at +0x18 -> index -> name table 0x01c3ccf0.
 * gw2_map_name walks Outer to the package, which is why every class read as "XCore". */
static void ac_name(uint32_t obj, char* out, size_t cap) {
    out[0] = '\0';
    if (!obj || !mp_ok(obj + 0x18u, 4u)) return;
    const uint32_t table = gw2_word(0x01c3ccf0u);
    if (!mp_ok(table, 4u)) return;
    const uint32_t idx = gw2_word(obj + 0x18u) & 0x000FFFFFu;
    if (!idx) return;
    const uint32_t slot = table + idx * 4u;
    if (!mp_ok(slot, 4u)) return;
    const uint32_t entry = gw2_word(slot);
    if (!entry || !mp_ok(entry, 0x14u)) return;
    const int wide = (MEM8(entry + 8u) & 1u) != 0;
    size_t n = 0u;
    for (; n + 1u < cap && n < 48u; ++n) {
        const uint32_t at = entry + 0x10u + (uint32_t)n * (wide ? 2u : 1u);
        if (!mp_ok(at, wide ? 2u : 1u)) break;
        const uint32_t ch = wide ? MEM16(at) : MEM8(at);
        if (!ch) break;
        out[n] = (ch < 0x80u) ? (char)ch : '?';
    }
    out[n] = '\0';
}

static void ac_report(void) {
    const uint32_t gworld = gw2_word(0x01c55b2cu);
    const uint32_t pl = (gworld && mp_ok(gworld + 0x3cu, 4u)) ? gw2_word(gworld + 0x3cu) : 0u;
    const uint32_t data = (pl && mp_ok(pl + 0x28u, 8u)) ? gw2_word(pl + 0x28u) : 0u;
    const uint32_t num  = (pl && mp_ok(pl + 0x28u, 8u)) ? gw2_word(pl + 0x2cu) : 0u;
    fprintf(stderr, "[ac#] tick=%llu gworld=0x%08x pl=0x%08x data=0x%08x num=%u\n",
            (unsigned long long)g_bs_tick_count, gworld, pl, data, num);
    int total = 0, pcs = 0, gi = 0, gfx = 0, named = 0;
    int wq = 0, wq_and_mgr = 0, zall = 0;
    static char wq_cls[8][64];
    uint32_t pc_ptr = 0u; char pc_name[64]; pc_name[0] = '\0';
    for (uint32_t i = 0u; i < num && i < 64u; ++i) {
        const uint32_t at = data + i * 4u;
        if (!data || !mp_ok(at, 4u)) break;
        const uint32_t actor = gw2_word(at);
        if (!actor) continue;
        total++;
        const uint32_t cls = mp_ok(actor + 0x20u, 4u) ? gw2_word(actor + 0x20u) : 0u;
        char cn[64]; cn[0] = '\0';
        if (cls) { ac_name(cls, cn, sizeof(cn)); if (cn[0]) named++; }
        if (cn[0]) {
            if (strstr(cn, "PlayerController")) { pcs++; if (!pc_ptr) { pc_ptr = actor; snprintf(pc_name, sizeof(pc_name), "%s", cn); } }
            if (strstr(cn, "GameInfo")) gi++;
            if (strstr(cn, "GFx") || strstr(cn, "HUD")) gfx++;
        }
        const uint32_t f1920 = mp_ok(actor + 0x1928u, 12u) ? gw2_word(actor + 0x1920u) : 0u;
        const uint32_t f1924 = mp_ok(actor + 0x1928u, 12u) ? gw2_word(actor + 0x1924u) : 0u;
        const uint32_t f1928 = mp_ok(actor + 0x1928u, 12u) ? gw2_word(actor + 0x1928u) : 0u;
        fprintf(stderr, "[ac#] i=%u actor=0x%08x class=0x%08x name=\"%s\"\n", i, actor, cls, cn);
        fprintf(stderr, "[ac2#] i=%u class=\"%s\" f1920=0x%08x f1924=0x%08x f1928=0x%08x\n",
                i, cn, f1920, f1924, f1928);
        /* Bucket: a "sensible {Data,Num}" pair is a plausible pointer + a small count. */
        const int q_ok = (f1924 > 0x1000u) && (f1928 <= 4096u);
        if (q_ok && f1920) wq_and_mgr++;
        else if (q_ok) { wq++; if (wq <= 8) { strncpy(wq_cls[wq-1], cn, 63); } }
        else if (!f1920 && !f1924 && !f1928) { zall++; }
    }
    fprintf(stderr, "[ac#] total=%d playercontrollers=%d gameinfo=%d gfx=%d named=%d\n",
            total, pcs, gi, gfx, named);
    fprintf(stderr, "[ac2#] with_queue=%d with_mgr=%d zero_all=%d\n", wq, wq_and_mgr, zall);
    for (int k = 0; k < wq && k < 8; ++k) fprintf(stderr, "[ac2#]   queue_class=\"%s\"\n", wq_cls[k]);
    if (pc_ptr) fprintf(stderr, "[ac#] PLAYERCONTROLLER actor=0x%08x class_name=\"%s\"\n", pc_ptr, pc_name);
    else fprintf(stderr, "[ac#] PLAYERCONTROLLER=NONE (no actor's class name contains PlayerController)\n");
    fflush(stderr);
}

/* Find the live InWorldMenuFlow object. Flows are UObjects, so scan a bounded arena range
 * for structures whose own FName (+0x18) resolves to the wanted name, with a plausible
 * vtable (+0x00) and class (+0x20). Names are read the DIRECT way (own FName through the
 * table at 0x01c3ccf0) -- the Outer walk returns package names and has misled us before. */
static int s_fo_done = 0;

static void fo_name(uint32_t obj, char* out, size_t cap) {
    out[0] = '\0';
    if (!obj || !mp_ok(obj + 0x18u, 4u)) return;
    const uint32_t table = gw2_word(0x01c3ccf0u);
    if (!mp_ok(table, 4u)) return;
    const uint32_t idx = gw2_word(obj + 0x18u) & 0x000FFFFFu;
    if (!idx) return;
    const uint32_t slot = table + idx * 4u;
    if (!mp_ok(slot, 4u)) return;
    const uint32_t entry = gw2_word(slot);
    if (!entry || !mp_ok(entry, 0x14u)) return;
    const int wide = (MEM8(entry + 8u) & 1u) != 0;
    size_t n = 0u;
    for (; n + 1u < cap && n < 48u; ++n) {
        const uint32_t at = entry + 0x10u + (uint32_t)n * (wide ? 2u : 1u);
        if (!mp_ok(at, wide ? 2u : 1u)) break;
        const uint32_t ch = wide ? MEM16(at) : MEM8(at);
        if (!ch) break;
        out[n] = (ch < 0x80u) ? (char)ch : '?';
    }
    out[n] = '\0';
}

static void fo_scan(void) {
    static const char* want[] = { "InWorldMenuFlow", "MainMenu_InWorld", NULL };
    /* Walk the actors' outer chain + the arena is unbounded, so instead scan every 4-byte
     * aligned candidate in the heap-like arena window for an object header shape:
     *   [+0x00] vtable in __DATA | [+0x18] FName index in table range | [+0x20] class ptr.
     * Bounded to 0x04000000..0x1a000000 (2 MB stride is NOT used: we step 4 bytes but only
     * touch words that pass a cheap plausibility test first). */
    int found = 0;
    const uint32_t lo = 0x04000000u, hi = 0x1a000000u;
    for (uint32_t a = lo; a + 0x24u < hi; a += 4u) {
        if (!mp_ok(a + 0x20u, 4u)) continue;
        const uint32_t vt = gw2_word(a);
        if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;
        const uint32_t fidx = gw2_word(a + 0x18u) & 0x000FFFFFu;
        if (!fidx) continue;
        char nm[64]; fo_name(a, nm, sizeof(nm));
        if (!nm[0]) continue;
        for (int w = 0; want[w]; ++w) {
            if (strcmp(nm, want[w]) != 0) continue;
            const uint32_t cls = gw2_word(a + 0x20u);
            char cn[64]; cn[0] = '\0';
            if (cls && mp_ok(cls + 0x18u, 4u)) fo_name(cls, cn, sizeof(cn));
            fprintf(stderr, "[fl#] flow=0x%08x name=\"%s\" class=0x%08x class_name=\"%s\" vtable=0x%08x\n",
                    a, nm, cls, cn, vt);
            found++;
            break;
        }
    }
    fprintf(stderr, "[fl#] scan found=%d\n", found);
    fflush(stderr);
}

/* One-shot PlayFlow. Pre-flight first: 0x0128bc06 is a 4-hop pointer read
 *   [0x01a3d6b4] -> [+0x00] -> [+0x3c] -> [+0x28] -> [+0x00]
 * with NO name lookup, so it can only return NULL if the chain is broken. We read the
 * chain OURSELVES first (safe, no guest call) and only then call FUN_01134ece. */
static int s_pl_state = 0;   /* 0=waiting 1=preflight-ok 2=unsafe 3=done */
static volatile int s_pl_busy = 0;   /* set for the DURATION of the guest call */

static uint32_t pl_preflight(void) {
    uint32_t a = gw2_word(0x01a3d6b4u);
    fprintf(stderr, "[pl#] chain hop0 [0x01a3d6b4]=0x%08x\n", a);
    if (!a || !mp_ok(a, 4u)) return 0u;
    a = gw2_word(a);
    fprintf(stderr, "[pl#] chain hop1 [hop0]=0x%08x\n", a);
    if (!a || !mp_ok(a + 0x3cu, 4u)) return 0u;
    a = gw2_word(a + 0x3cu);
    fprintf(stderr, "[pl#] chain hop2 [+0x3c]=0x%08x\n", a);
    if (!a || !mp_ok(a + 0x28u, 4u)) return 0u;
    a = gw2_word(a + 0x28u);
    fprintf(stderr, "[pl#] chain hop3 [+0x28]=0x%08x\n", a);
    if (!a || !mp_ok(a, 4u)) return 0u;
    a = gw2_word(a);
    fprintf(stderr, "[pl#] chain hop4 [hop3]=0x%08x  <-- would be FUN_0128bc06\'s return\n", a);
    return a;
}

/* Diagnose the four NULL indirect sites PlayFlow hit. For the vtable site this reads the
 * runtime object's vtable and reports slot +0x94, plus the object's class, so the runtime
 * value can be compared with the image. No behaviour is changed. */
static int s_ns_done = 0;
static void ns2_report(const char* when);
static uint32_t s_ns2_dummy(void);

static void ns_report(void) {
    fprintf(stderr, "[ns#] --- NULL site diagnosis ---\n");
    /* 1: 0x01193cf7 -- call dword ptr [edx+0x94], edx = *object (its vtable), object = the
     *    FXActiveScreenFlowNode returned by FUN_0113dea8 and passed as param_2. */
    fprintf(stderr, "[ns#] site=0x01193cf7 kind=vtable_slot obj=param_2 of FUN_01193ca6 slot=0x94\n");
    fprintf(stderr, "[ns#]   the object is the FXActiveScreenFlowNode whose vtable lives at [obj+0].\n");
    fprintf(stderr, "[ns#] site=0x007e7f88 kind=indirect_reg call eax (eax=0) -- register, not a table\n");
    fprintf(stderr, "[ns#] site=0x00efec7e kind=indirect_reg call edi (edi=0) -- register, not a table\n");
    fprintf(stderr, "[ns#] site=0x00945635 kind=indirect_reg x3 -- register dispatch\n");
    fflush(stderr);
}

/* The decisive read for the vtable NULL: at FUN_01193ca6 entry the node object arrives as
 * [esp+4] (param_1 is the manager, [esp+8] is the node). Read the node's own vtable and
 * compare against the IMAGE vtable for XScreenFlowNode_PlayScreenFlow (0x1b86218). */
static void ns_read_node(X86Cpu* cpu) {
    /* At a call-hook entry ESP points at the return address, so the callee's [ebp+8]/[ebp+0xc]
     * are [esp+8]/[esp+0xc] from the hook's perspective -- but the hook runs BEFORE the
     * callee's prologue, so read them relative to ESP: arg1=[esp+4], arg2=[esp+8].
     * FUN_01193ca6 does `mov edi,[ebp+8]` (mgr) and `mov eax,[ebp+0xc]` (node, 0x1193cd0). */
    /* Read BOTH candidate layouts and log the raw stack, so the argument position is
     * established from data rather than assumed. */
    const uint32_t s0 = mp_ok(cpu->esp, 4u) ? MEM32(cpu->esp) : 0u;
    const uint32_t s4 = mp_ok(cpu->esp + 4u, 4u) ? MEM32(cpu->esp + 4u) : 0u;
    const uint32_t s8 = mp_ok(cpu->esp + 8u, 4u) ? MEM32(cpu->esp + 8u) : 0u;
    const uint32_t s12 = mp_ok(cpu->esp + 12u, 4u) ? MEM32(cpu->esp + 12u) : 0u;
    fprintf(stderr, "[ns#] stack esp=0x%08x [0]=0x%08x [4]=0x%08x [8]=0x%08x [12]=0x%08x ebp=0x%08x\n",
            cpu->esp, s0, s4, s8, s12, cpu->ebp);
    /* ebp-relative is authoritative once the prologue has run; use it when valid. */
    /* The hook fires AFTER the prologue pushed ebp, so the frame is live: [ebp+8]=mgr,
     * [ebp+0xc]=node. 0x0f1a5eed is our own sentinel, so reject it explicitly. */
    const int ebp_ok = cpu->ebp >= 0x1000u && (size_t)cpu->ebp + 16u <= g_x86_arena.size;
    uint32_t mgr  = ebp_ok ? MEM32(cpu->ebp + 8u) : s4;
    uint32_t node = ebp_ok ? MEM32(cpu->ebp + 12u) : s8;
    if (node == 0x0F1A5EEDu || mgr == 0x0F1A5EEDu) {
        fprintf(stderr, "[ns#] skipping a frame that holds our return sentinel (mgr=0x%08x node=0x%08x)\n", mgr, node);
    }
    fprintf(stderr, "[ns#] frame mgr=0x%08x node=0x%08x\n", mgr, node);
    if (!node || !mp_ok(node, 0x24u)) { fprintf(stderr, "[ns#] node unreadable 0x%08x\n", node); fflush(stderr); return; }
    const uint32_t vt = gw2_word(node);
    const uint32_t slot_run = (vt && mp_ok(vt + 0x94u, 4u)) ? gw2_word(vt + 0x94u) : 0u;
    const uint32_t slot_img = gw2_word(0x01b86218u + 0x94u);
    const uint32_t cls = mp_ok(node + 0x20u, 4u) ? gw2_word(node + 0x20u) : 0u;
    char cn[64]; cn[0] = '\0';
    if (cls && mp_ok(cls + 0x18u, 4u)) {
        const uint32_t table = gw2_word(0x01c3ccf0u);
        const uint32_t idx = gw2_word(cls + 0x18u) & 0x000FFFFFu;
        if (table && idx && mp_ok(table + idx * 4u, 4u)) {
            const uint32_t e = gw2_word(table + idx * 4u);
            if (e && mp_ok(e, 0x14u)) {
                const int wide = (MEM8(e + 8u) & 1u) != 0;
                size_t n = 0u;
                for (; n + 1u < sizeof(cn) && n < 48u; ++n) {
                    const uint32_t at = e + 0x10u + (uint32_t)n * (wide ? 2u : 1u);
                    if (!mp_ok(at, wide ? 2u : 1u)) break;
                    const uint32_t ch = wide ? MEM16(at) : MEM8(at);
                    if (!ch) break;
                    cn[n] = (ch < 0x80u) ? (char)ch : '?';
                }
                cn[n] = '\0';
            }
        }
    }
    fprintf(stderr, "[ns#] obj=0x%08x vt=0x%08x vt_is_1b86218=%d slot_run=0x%08x slot_img=0x%08x cls=0x%08x cls_name=\"%s\" mgr=0x%08x\n",
            node, vt, vt == 0x01b86218u ? 1 : 0, slot_run, slot_img, cls, cn, mgr);
    if (vt == 0x01b86218u && slot_run == 0u) fprintf(stderr, "[ns#] CASE_CTOR_NEVER_RAN\n");
    else if (vt == 0x01b86218u) fprintf(stderr, "[ns#] CASE_VTABLE_OK slot matches image\n");
    else fprintf(stderr, "[ns#] CASE_VTABLE_NOT_LOADED vt=0x%08x (image 0x01b86218) slot_img=0x%08x\n", vt, slot_img);
    fflush(stderr);
}

/* Hook-free node readback. FUN_01193ca6 appends a 12-byte {node, uVar1, 0} element to the
 * TArray at manager+0x40. Read that array AFTER the call returns, from the tick path -- no
 * call hook, so no stale frames. */
static uint32_t s_ns2_mgr = 0u;
static int s_ns2_done = 0;

static void ns2_name(uint32_t obj, char* out, size_t cap) {
    out[0] = '\0';
    if (!obj || !mp_ok(obj + 0x18u, 4u)) return;
    const uint32_t table = gw2_word(0x01c3ccf0u);
    const uint32_t idx = gw2_word(obj + 0x18u) & 0x000FFFFFu;
    if (!table || !idx || !mp_ok(table + idx * 4u, 4u)) return;
    const uint32_t e = gw2_word(table + idx * 4u);
    if (!e || !mp_ok(e, 0x14u)) return;
    const int wide = (MEM8(e + 8u) & 1u) != 0;
    size_t n = 0u;
    for (; n + 1u < cap && n < 48u; ++n) {
        const uint32_t at = e + 0x10u + (uint32_t)n * (wide ? 2u : 1u);
        if (!mp_ok(at, wide ? 2u : 1u)) break;
        const uint32_t ch = wide ? MEM16(at) : MEM8(at);
        if (!ch) break;
        out[n] = (ch < 0x80u) ? (char)ch : '?';
    }
    out[n] = '\0';
}

static void ns2_report(const char* when) {
    if (!s_ns2_mgr) { fprintf(stderr, "[ns2#] when=%s mgr=NULL -- call FUN_0113dea8 first\n", when); fflush(stderr); return; }
    const uint32_t data = mp_ok(s_ns2_mgr + 0x40u, 8u) ? gw2_word(s_ns2_mgr + 0x40u) : 0u;
    const uint32_t num  = mp_ok(s_ns2_mgr + 0x40u, 8u) ? gw2_word(s_ns2_mgr + 0x44u) : 0u;
    fprintf(stderr, "[ns2#] when=%s mgr=0x%08x data=0x%08x num=%u\n", when, s_ns2_mgr, data, num);
    for (uint32_t i = 0u; i < num && i < 32u; ++i) {
        if (!data || !mp_ok(data + i * 12u, 12u)) break;
        const uint32_t node = gw2_word(data + i * 12u);
        if (!node || !mp_ok(node, 0x24u)) continue;
        const uint32_t vt = gw2_word(node);
        const uint32_t s94 = (vt && mp_ok(vt + 0x94u, 4u)) ? gw2_word(vt + 0x94u) : 0u;
        const uint32_t img = gw2_word(0x01b86218u + 0x94u);
        const uint32_t cls = gw2_word(node + 0x20u);
        char cn[64]; cn[0] = '\0';
        if (cls) ns2_name(cls, cn, sizeof(cn));
        fprintf(stderr, "[ns2#] i=%u node=0x%08x vt=0x%08x slot94=0x%08x img=0x%08x cls=0x%08x cls_name=\"%s\"\n",
                i, node, vt, s94, img, cls, cn);
        if (vt == 0x01b86218u && s94 == 0u) fprintf(stderr, "[ns2#]   CASE_CTOR_NEVER_RAN\n");
        else if (s94 == 0x011928eeu) fprintf(stderr, "[ns2#]   CASE_SLOT_OK\n");
        else if (s94 == 0u && vt) fprintf(stderr, "[ns2#]   CASE_VTABLE_NOT_LOADED\n");
        if (cn[0] && !strstr(cn, "ScreenFlow")) fprintf(stderr, "[ns2#]   CASE_WRONG_CLASS\n");
    }
    fflush(stderr);
}

/* Fallback (the task allows it): no hook, no helper call -- scan the arena for a {Data,Num}
 * pair at +0x40/+0x44 whose 12-byte elements point at objects whose class name contains
 * ScreenFlow. This finds the manager and its node array directly. */
static void ns3_scan(void) {
    int found = 0;
    const uint32_t lo = 0x04000000u, hi = 0x1a000000u;
    for (uint32_t m = lo; m + 0x48u < hi; m += 4u) {
        if (!mp_ok(m + 0x40u, 8u)) continue;
        const uint32_t d = gw2_word(m + 0x40u);
        const uint32_t n = gw2_word(m + 0x44u);
        if (!d || n == 0u || n > 32u || !mp_ok(d, 12u)) continue;
        const uint32_t e0 = gw2_word(d);
        if (!e0 || !mp_ok(e0, 0x24u)) continue;
        const uint32_t vt = gw2_word(e0);
        if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;
        const uint32_t cls = gw2_word(e0 + 0x20u);
        char cn[64]; cn[0] = '\0';
        if (cls) ns2_name(cls, cn, sizeof(cn));
        if (!cn[0] || !strstr(cn, "ScreenFlow")) continue;
        found++;
        fprintf(stderr, "[ns3#] mgr=0x%08x data=0x%08x num=%u first_cls=\"%s\"\n", m, d, n, cn);
        for (uint32_t i = 0u; i < n && i < 16u; ++i) {
            if (!mp_ok(d + i * 12u, 12u)) break;
            const uint32_t node = gw2_word(d + i * 12u);
            if (!node || !mp_ok(node, 0x24u)) continue;
            const uint32_t nvt = gw2_word(node);
            const uint32_t s94 = (nvt && mp_ok(nvt + 0x94u, 4u)) ? gw2_word(nvt + 0x94u) : 0u;
            const uint32_t img = gw2_word(0x01b86218u + 0x94u);
            const uint32_t ncls = gw2_word(node + 0x20u);
            char nn[64]; nn[0] = '\0';
            if (ncls) ns2_name(ncls, nn, sizeof(nn));
            fprintf(stderr, "[ns2#] i=%u node=0x%08x vt=0x%08x slot94=0x%08x img=0x%08x cls=0x%08x cls_name=\"%s\"\n",
                    i, node, nvt, s94, img, ncls, nn);
            if (nvt == 0x01b86218u && s94 == 0u) fprintf(stderr, "[ns2#]   CASE_CTOR_NEVER_RAN\n");
            else if (s94 == 0x011928eeu) fprintf(stderr, "[ns2#]   CASE_SLOT_OK\n");
            else if (s94 == 0u) fprintf(stderr, "[ns2#]   CASE_VTABLE_NOT_LOADED\n");
            else if (nn[0] && !strstr(nn, "ScreenFlow")) fprintf(stderr, "[ns2#]   CASE_WRONG_CLASS\n");
        }
        if (found >= 3) break;
    }
    fprintf(stderr, "[ns3#] managers found=%d\n", found);
    fflush(stderr);
}

/* Walk FUN_0113dea8's chain by hand. It returns [param_1+0x1920], and when
 * [GEngineObj+0x1bc] is non-null AND its flag bit (>>4)&1 is set, it instead returns
 * [[[[GEngineObj+0x1b0]]+0x2c]+0x1920]. Note the OUTER field read is at +0x1920, not the
 * +0x1c the decompiler printed (that was a section_base fold). */
static void ui_chain(void) {
    const uint32_t ge = gw2_word(0x01a3d5a4u);          /* PTR_DAT_01a3d5a4 */
    fprintf(stderr, "[ui#] GEobj_ptr=0x%08x\n", ge);
    if (!ge || !mp_ok(ge, 4u)) { fprintf(stderr, "[ui#] uilookup=NULL_AT_hop0 ptr\n"); fflush(stderr); return; }
    const uint32_t engine = gw2_word(ge);
    const uint32_t h1 = (engine && mp_ok(engine + 0x1bcu, 4u)) ? gw2_word(engine + 0x1bcu) : 0u;
    fprintf(stderr, "[ui#] hop1 engine=0x%08x [engine+0x1bc]=0x%08x\n", engine, h1);
    uint32_t flag = 0u;
    if (h1 && mp_ok(h1 + 0x12cu, 4u)) flag = (gw2_word(h1 + 0x12cu) >> 4) & 1u;
    fprintf(stderr, "[ui#] hop1 flag (h1+0x12c>>4)&1 = %u   [h1+0x338]=0x%08x\n",
            flag, (h1 && mp_ok(h1 + 0x338u, 4u)) ? gw2_word(h1 + 0x338u) : 0u);
    const uint32_t h2 = (engine && mp_ok(engine + 0x1b0u, 4u)) ? gw2_word(engine + 0x1b0u) : 0u;
    fprintf(stderr, "[ui#] hop2 [engine+0x1b0]=0x%08x\n", h2);
    const uint32_t h3 = (h2 && mp_ok(h2, 4u)) ? gw2_word(h2) : 0u;
    fprintf(stderr, "[ui#] hop3 [[..0x1b0]]=0x%08x\n", h3);
    const uint32_t h4 = (h3 && mp_ok(h3 + 0x2cu, 4u)) ? gw2_word(h3 + 0x2cu) : 0u;
    fprintf(stderr, "[ui#] hop4 [hop3+0x2c]=0x%08x\n", h4);
    const uint32_t h5 = (h4 && mp_ok(h4 + 0x1920u, 4u)) ? gw2_word(h4 + 0x1920u) : 0u;
    fprintf(stderr, "[ui#] hop5 [hop4+0x1920]=0x%08x  <-- the returned manager path\n", h5);
    fprintf(stderr, "[ui#] hop1=0x%08x hop2=0x%08x hop3=0x%08x hop4=0x%08x hop5=0x%08x\n", h1, h2, h3, h4, h5);
    if (!h1) fprintf(stderr, "[ui#] uilookup=NULL_AT_hop1 [GEngineObj+0x1bc] is NULL\n");
    else if (!flag) fprintf(stderr, "[ui#] uilookup=NULL_AT_hop1_flag flag bit clear -> helper skipped\n");
    else if (!h2) fprintf(stderr, "[ui#] uilookup=NULL_AT_hop2 [engine+0x1b0] is NULL\n");
    else if (!h3) fprintf(stderr, "[ui#] uilookup=NULL_AT_hop3 deref of hop2 is NULL\n");
    else if (!h4) fprintf(stderr, "[ui#] uilookup=NULL_AT_hop4 [hop3+0x2c] is NULL\n");
    else if (!h5) fprintf(stderr, "[ui#] uilookup=NULL_AT_hop5 [hop4+0x1920] is NULL\n");
    else fprintf(stderr, "[ui#] uilookup=WORKS manager=0x%08x\n", h5);
    fflush(stderr);
}

/* Who writes the UI manager pointer at +0x1920? Measure it on the live player controller
 * at ticks 10 and 60, and record whether any non-zero value ever appears. */
static int s_um_t10 = 0, s_um_t60 = 0;

static void um_read(const char* when, uint32_t pc) {
    if (!pc || !mp_ok(pc + 0x1930u, 4u)) {
        fprintf(stderr, "[um#] when=%s pc=0x%08x unreadable\n", when, pc);
        fflush(stderr); return;
    }
    fprintf(stderr, "[um#] when=%s pc=0x%08x m1920=0x%08x m1924=0x%08x m1928=0x%08x m192c=0x%08x\n",
            when, pc, gw2_word(pc + 0x1920u), gw2_word(pc + 0x1924u),
            gw2_word(pc + 0x1928u), gw2_word(pc + 0x192cu));
    fflush(stderr);
}

/* Same-run one-shot: capture pc and flow from THIS run's census at tick 10, then call
 * PlayFlow at tick 60. No address from any earlier run is used anywhere. */
static uint32_t s_one_pc = 0u, s_one_flow = 0u, s_one_mgr = 0u;
static int s_one_state = 0;   /* 0=wait 1=captured 2=aborted 3=called */
static volatile int s_one_busy = 0;

static void one_capture(void) {
    const uint32_t gw = gw2_word(0x01c55b2cu);
    const uint32_t pl = (gw && mp_ok(gw + 0x3cu, 4u)) ? gw2_word(gw + 0x3cu) : 0u;
    const uint32_t dat = (pl && mp_ok(pl + 0x28u, 8u)) ? gw2_word(pl + 0x28u) : 0u;
    const uint32_t num = (pl && mp_ok(pl + 0x28u, 8u)) ? gw2_word(pl + 0x2cu) : 0u;
    char pcn[64] = "";
    for (uint32_t i = 0u; i < num && i < 64u && !s_one_pc; ++i) {
        if (!dat || !mp_ok(dat + i * 4u, 4u)) break;
        const uint32_t a = gw2_word(dat + i * 4u);
        if (!a || !mp_ok(a + 0x24u, 20u)) continue;
        const uint32_t c = gw2_word(a + 0x20u);
        if (!c) continue;
        char cn[64]; cn[0] = '\0';
        ac_name(c, cn, sizeof(cn));
        if (strstr(cn, "PlayerController")) { s_one_pc = a; snprintf(pcn, sizeof(pcn), "%s", cn); }
    }
    /* Flow: arena scan for the object whose own name is InWorldMenuFlow. */
    char fn2[64] = "";
    for (uint32_t a = 0x04000000u; a + 0x24u < 0x1a000000u && !s_one_flow; a += 4u) {
        if (!mp_ok(a + 0x20u, 4u)) continue;
        const uint32_t vt = gw2_word(a);
        if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;
        if (!(gw2_word(a + 0x18u) & 0x000FFFFFu)) continue;
        char nm[64]; nm[0] = '\0';
        fo_name(a, nm, sizeof(nm));
        if (nm[0] && strcmp(nm, "InWorldMenuFlow") == 0) { s_one_flow = a; snprintf(fn2, sizeof(fn2), "%s", nm); }
    }
    const uint32_t f1920 = (s_one_pc && mp_ok(s_one_pc + 0x1928u, 12u)) ? gw2_word(s_one_pc + 0x1920u) : 0u;
    s_one_mgr = f1920;
    char mcn[64] = "";
    if (s_one_mgr && mp_ok(s_one_mgr + 0x18u, 4u)) {
        const uint32_t mc = (mp_ok(s_one_mgr + 0x20u, 4u)) ? gw2_word(s_one_mgr + 0x20u) : 0u;
        if (mc) ac_name(mc, mcn, sizeof(mcn));
    }
    fprintf(stderr, "[one#] tick=10 pc=0x%08x pc_cls=\"%s\" pc_f1920=0x%08x mgr=0x%08x mgr_cls=\"%s\" flow=0x%08x flow_cls=\"%s\"\n",
            s_one_pc, pcn, f1920, s_one_mgr, mcn, s_one_flow, fn2);
    if (!s_one_pc || !s_one_flow || !s_one_mgr) {
        s_one_state = 2;
        fprintf(stderr, "[one#] ABORT reason=%s missing\n",
                !s_one_pc ? "pc" : (!s_one_flow ? "flow" : "mgr"));
    } else s_one_state = 1;
    fflush(stderr);
}

/* vt2: find the object behind 0x01193cf7 same-run, hex-dump it, and check whether its
 * vtable slot +0x94 changes between tick 10 and just before the tick-60 call. */
static uint32_t s_vt2_node = 0u, s_vt2_slot_t10 = 0u, s_vt2_vt_t10 = 0u;
static int s_vt2_got_t10 = 0;

static uint32_t vt2_find_node(void) {
    /* Scan the arena for a {Data,Num} pair at mgr+0x40/+0x44 whose elements' class name
     * contains ScreenFlowNode -- the same shape FUN_01193ca6 appends to. */
    for (uint32_t m = 0x04000000u; m + 0x48u < 0x1a000000u; m += 4u) {
        if (!mp_ok(m + 0x40u, 8u)) continue;
        const uint32_t d = gw2_word(m + 0x40u);
        const uint32_t n = gw2_word(m + 0x44u);
        if (!d || n == 0u || n > 32u || !mp_ok(d, 12u)) continue;
        const uint32_t e0 = gw2_word(d);
        if (!e0 || !mp_ok(e0, 0x24u)) continue;
        const uint32_t vt = gw2_word(e0);
        if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;
        const uint32_t cls = gw2_word(e0 + 0x20u);
        if (!cls) continue;
        char cn[64]; cn[0] = '\0';
        ac_name(cls, cn, sizeof(cn));
        /* the live node class is XSeqAct_PlayScreenFlow (measured), not *ScreenFlowNode. */
        if (cn[0] && (strstr(cn, "ScreenFlow") || strstr(cn, "SeqAct_PlayScreen"))) return e0;
    }
    return 0u;
}

static void vt2_dump(void) {
    if (!s_vt2_node) s_vt2_node = vt2_find_node();
    const uint32_t node = s_vt2_node;
    if (!node) { fprintf(stderr, "[vt2#] node NOT FOUND\n"); fflush(stderr); return; }
    const uint32_t vt = mp_ok(node, 4u) ? gw2_word(node) : 0u;
    const uint32_t s94 = (vt && mp_ok(vt + 0x94u, 4u)) ? gw2_word(vt + 0x94u) : 0u;
    const int in_data  = (vt >= 0x01a3b000u && vt < 0x01cfb000u);
    const int in_arena = (vt >= 0x04000000u && vt < 0x1a000000u);
    fprintf(stderr, "[vt2#] node=0x%08x vt=0x%08x slot94=0x%08x in_data=%d in_arena=%d img_vt_ok=%d\n",
            node, vt, s94, in_data, in_arena, vt == 0x01b86218u ? 1 : 0);
    fprintf(stderr, "[vt2#] ranges: __TEXT 0x001000..0x1a3b000  __DATA 0x1a3b000..0x1cfb000  arena 0x04000000..0x1a000000\n");
    const uint32_t s2 = s94;
    fprintf(stderr, "[vt2#] slot94=0x%08x in_text=%d in_data=%d in_arena=%d\n", s2,
            (s2 >= 0x1000u && s2 < 0x1a3b000u), (s2 >= 0x1a3b000u && s2 < 0x1cfb000u),
            (s2 >= 0x4000000u && s2 < 0x1a000000u));
    fprintf(stderr, "[vt2#] node dump:");
    for (int k = 0; k < 16; ++k) {
        if (!mp_ok(node + (uint32_t)k * 4u, 4u)) break;
        fprintf(stderr, " %08x", gw2_word(node + (uint32_t)k * 4u));
    }
    fprintf(stderr, "\n");
    if (s_vt2_got_t10) {
        fprintf(stderr, "[vt2#] slot_t10=0x%08x slot_now=0x%08x changed=%d vt_same=%d\n",
                s_vt2_slot_t10, s94, s94 != s_vt2_slot_t10 ? 1 : 0, vt == s_vt2_vt_t10 ? 1 : 0);
    }
    fflush(stderr);
}

/* Compare the live arena copy of vtable 0x01b86004 against the shipped image, dword by
 * dword, to decide DATA_COPY_WRONG vs RELOCATION_WRONG vs TABLE_OVERWRITTEN_AT_RUNTIME. */
static int s_dc_done = 0;

static const uint32_t dc_img[32] = {
0x01195122u,0x0119513cu,0x01195188u,0x01195194u,0x011951a0u,0x011945a2u,0x01194614u,0x011951bcu,
0x011951c8u,0x011951d6u,0xffffffd4u,0x01b86060u,0x011951f0u,0x0119520au,0x0096986cu,0x00cabdecu,
0x00acbaa8u,0x00cabdf4u,0x00acbab0u,0x011947c0u,0x00acbab8u,0x00cabe04u,0x00000000u,0x00000008u,
0x016fbe30u,0x00000000u,0x00000003u,0x01b0a2c8u,0x00000002u,0x01acf670u,0x00002802u,0x01a6f810u
};
static const uint32_t dc_img_hi[8] = {0x00002c02u, 0x00000000u, 0x00000000u, 0x00000000u, 0x01b86138u, 0x01195256u, 0x011952b2u, 0x0080541au};
static void dc_report(void) {
    const uint32_t vt = 0x01b86004u;
    fprintf(stderr, "[cmp#] vtable=0x%08x (32 dwords, arena vs image)\n", vt);
    for (int row = 0; row < 4; ++row) {
        const uint32_t base = vt + (uint32_t)row * 32u;
        fprintf(stderr, "[cmp#] arena  +0x%03x:", row * 32);
        for (int k = 0; k < 8; ++k) {
            const uint32_t a = base + (uint32_t)k * 4u;
            fprintf(stderr, " %08x", mp_ok(a, 4u) ? MEM32(a) : 0u);
        }
        fprintf(stderr, "\n");
    }
    int same = 0, first_diff = -1;
    for (int k = 0; k < 32; ++k) {
        const uint32_t a = vt + (uint32_t)k * 4u;
        const uint32_t run = mp_ok(a, 4u) ? MEM32(a) : 0u;
        fprintf(stderr, "[cmp#] slot=0x%03x arena=0x%08x image=0x%08x same=%d\n",
                k * 4, run, dc_img[k], (run == dc_img[k]) ? 1 : 0);
        if (run == dc_img[k]) same++; else if (first_diff < 0) first_diff = k * 4;
    }
    fprintf(stderr, "[cmp#] slots=32 same=%d first_diff=0x%x\n", same, first_diff < 0 ? 0 : first_diff);
    /* The dispatch reads +0x94, which is outside the first 32 slots. Dump 0x80..0xa0. */
    int same2 = 0, fd2 = -1;
    for (int k = 0; k < 8; ++k) {
        const uint32_t o = 0x80u + (uint32_t)k * 4u;
        const uint32_t a = vt + o;
        const uint32_t run = mp_ok(a, 4u) ? MEM32(a) : 0u;
        const uint32_t img = dc_img_hi[k];
        fprintf(stderr, "[cmp#] hi slot=0x%03x arena=0x%08x image=0x%08x same=%d\n",
                o, run, img, (run == img) ? 1 : 0);
        if (run == img) same2++; else if (fd2 < 0) fd2 = (int)o;
    }
    fprintf(stderr, "[cmp#] hi_slots=8 same=%d first_diff=0x%x\n", same2, fd2 < 0 ? 0 : fd2);
    fflush(stderr);
}

/* Enumerate every object whose own name is InWorldMenuFlow and dump each one's +0x28. */
static int s_imo_done = 0;

static void imo_scan(void) {
    int total = 0, in_arena = 0, in_data = 0, live = 0;
    uint32_t live_obj = 0u, live_f28 = 0u;
    for (uint32_t a = 0x04000000u; a + 0x30u < 0x1a000000u; a += 4u) {
        if (!mp_ok(a + 0x20u, 4u)) continue;
        const uint32_t vt = gw2_word(a);
        if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;
        if (!(gw2_word(a + 0x18u) & 0x000FFFFFu)) continue;
        char nm[64]; nm[0] = '\0';
        fo_name(a, nm, sizeof(nm));
        if (!nm[0] || strcmp(nm, "InWorldMenuFlow") != 0) continue;
        total++;
        const uint32_t cls = gw2_word(a + 0x20u);
        char cn[64]; cn[0] = '\0';
        if (cls && mp_ok(cls + 0x18u, 4u)) ac_name(cls, cn, sizeof(cn));
        const uint32_t f28 = mp_ok(a + 0x2cu, 4u) ? gw2_word(a + 0x28u) : 0u;
        fprintf(stderr, "[imo#] obj=0x%08x name=\"%s\" cls=0x%08x cls_name=\"%s\" vt=0x%08x f28=0x%08x\n",
                a, nm, cls, cn, vt, f28);
        if (f28) {
            const int ia = (f28 >= 0x04000000u && f28 < 0x1a000000u);
            const int id = (f28 >= 0x01a3b000u && f28 < 0x01cfb000u);
            if (ia) in_arena++; else if (id) in_data++;
            const uint32_t first = mp_ok(f28, 4u) ? gw2_word(f28) : 0u;
            uint32_t fc = 0u; char fcn[64]; fcn[0] = '\0';
            if (ia && mp_ok(f28 + 0x20u, 4u)) { fc = gw2_word(f28 + 0x20u); if (fc) ac_name(fc, fcn, sizeof(fcn)); }
            fprintf(stderr, "[imo#]  f28=0x%08x in_arena=%d in_data=%d first=0x%08x first_cls=0x%08x first_cls_name=\"%s\"\n",
                    f28, ia, id, first, fc, fcn);
            if (ia && fcn[0] && strstr(fcn, "ScreenFlowNode")) { live++; live_obj = a; live_f28 = f28; }
        }
    }
    fprintf(stderr, "[imo#] total=%d f28_in_arena=%d f28_in_data=%d live=%d\n", total, in_arena, in_data, live);
    if (live) fprintf(stderr, "[imo#] LIVE_INSTANCE obj=0x%08x f28=0x%08x\n", live_obj, live_f28);
    else fprintf(stderr, "[imo#] NO live instance (no f28 points at a ScreenFlowNode)\n");
    fflush(stderr);
}

/* Entry-time argument capture for FUN_01193ca6. At a call hook the callee's prologue has
 * NOT run, so [esp+4]/[esp+8] are the two arguments -- they cannot be stale. */
static int s_ca6_n = 0;

static void ca6_entry(X86Cpu* cpu) {
    if (s_ca6_n >= 16) return;
    const uint32_t a1 = mp_ok(cpu->esp + 4u, 4u) ? MEM32(cpu->esp + 4u) : 0u;
    const uint32_t a2 = mp_ok(cpu->esp + 8u, 4u) ? MEM32(cpu->esp + 8u) : 0u;
    const uint32_t first = (a2 && mp_ok(a2, 4u)) ? gw2_word(a2) : 0u;
    char cn[64]; cn[0] = '\0';
    if (a2 && mp_ok(a2 + 0x20u, 4u)) {
        const uint32_t c = gw2_word(a2 + 0x20u);
        if (c && mp_ok(c + 0x18u, 4u)) ac_name(c, cn, sizeof(cn));
    }
    s_ca6_n++;
    const uint32_t ret = mp_ok(cpu->esp, 4u) ? MEM32(cpu->esp) : 0u;
    const uint32_t w4  = mp_ok(cpu->esp + 4u, 4u) ? MEM32(cpu->esp + 4u) : 0u;
    const uint32_t w8  = mp_ok(cpu->esp + 8u, 4u) ? MEM32(cpu->esp + 8u) : 0u;
    const uint32_t w12 = mp_ok(cpu->esp + 12u, 4u) ? MEM32(cpu->esp + 12u) : 0u;
    fprintf(stderr, "[ca6#] n=%d tick=%llu ret=0x%08x ret_is_expected=%d esp=0x%08x w4=0x%08x w8=0x%08x w12=0x%08x\n",
            s_ca6_n, (unsigned long long)g_bs_tick_count, ret, (ret == 0x0113e3a8u) ? 1 : 0,
            cpu->esp, w4, w8, w12);
    fprintf(stderr, "[ca6#] arg1=0x%08x arg2=0x%08x arg2_first=0x%08x arg2_cls=\"%s\" esp=0x%08x\n",
            a1, a2, first, cn, cpu->esp);
    /* Where does first+0x94 land? */
    const uint32_t t = first + 0x94u;
    fprintf(stderr, "[ca6#]   first+0x94=0x%08x in_text=%d in_data=%d in_arena=%d\n",
            t, (t >= 0x1000u && t < 0x1a3b000u), (t >= 0x1a3b000u && t < 0x1cfb000u),
            (t >= 0x4000000u && t < 0x1a000000u));
    fflush(stderr);
}

/* pw: pass the PLAYER CONTROLLER as owner (not the manager). FUN_0113e354(owner,...) does
 * FUN_0113dea8(owner) = [owner+0x1920], so the owner must be the thing that HOLDS the
 * manager. Pre-check [flow+0x28] is an arena node whose [0] is in __DATA. */
static uint32_t s_pw_pc = 0u, s_pw_flow = 0u;
static int s_pw_state = 0;   /* 0=wait 1=ready 2=abort 3=done */
static volatile int s_pw_busy = 0;

static uint32_t pw_class_name(uint32_t obj, char* out, size_t cap) {
    out[0] = '\0';
    if (!obj || !mp_ok(obj + 0x20u, 4u)) return 0u;
    const uint32_t c = gw2_word(obj + 0x20u);
    if (c && mp_ok(c + 0x18u, 4u)) ac_name(c, out, cap);
    return c;
}

static void pw_capture(void) {
    const uint32_t gw = gw2_word(0x01c55b2cu);
    const uint32_t pl = (gw && mp_ok(gw + 0x3cu, 4u)) ? gw2_word(gw + 0x3cu) : 0u;
    const uint32_t dat = (pl && mp_ok(pl + 0x28u, 8u)) ? gw2_word(pl + 0x28u) : 0u;
    const uint32_t num = (pl && mp_ok(pl + 0x28u, 8u)) ? gw2_word(pl + 0x2cu) : 0u;
    for (uint32_t i = 0u; i < num && i < 64u && !s_pw_pc; ++i) {
        if (!dat || !mp_ok(dat + i * 4u, 4u)) break;
        const uint32_t a = gw2_word(dat + i * 4u);
        if (!a || !mp_ok(a + 0x24u, 20u)) continue;
        char cn[64]; pw_class_name(a, cn, sizeof(cn));
        if (strstr(cn, "PlayerController")) s_pw_pc = a;
    }
    for (uint32_t a = 0x04000000u; a + 0x30u < 0x1a000000u && !s_pw_flow; a += 4u) {
        if (!mp_ok(a + 0x20u, 4u)) continue;
        const uint32_t vt = gw2_word(a);
        if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;
        if (!(gw2_word(a + 0x18u) & 0x000FFFFFu)) continue;
        char nm[64]; nm[0] = '\0';
        fo_name(a, nm, sizeof(nm));
        if (nm[0] && strcmp(nm, "InWorldMenuFlow") == 0) s_pw_flow = a;
    }
    char pcn[64] = "", mcn[64] = "", ncn[64] = "";
    const uint32_t m = (s_pw_pc && mp_ok(s_pw_pc + 0x1924u, 4u)) ? gw2_word(s_pw_pc + 0x1920u) : 0u;
    if (m) pw_class_name(m, mcn, sizeof(mcn));
    const uint32_t node = (s_pw_flow && mp_ok(s_pw_flow + 0x2cu, 4u)) ? gw2_word(s_pw_flow + 0x28u) : 0u;
    const uint32_t nvt = (node && mp_ok(node, 4u)) ? gw2_word(node) : 0u;
    if (node) pw_class_name(node, ncn, sizeof(ncn));
    if (s_pw_pc) pw_class_name(s_pw_pc, pcn, sizeof(pcn));
    fprintf(stderr, "[pw#] pc=0x%08x pc_cls=\"%s\" m=[pc+0x1920]=0x%08x m_cls=\"%s\" flow=0x%08x node=[flow+0x28]=0x%08x node_cls=\"%s\" node_vt=[node]=0x%08x\n",
            s_pw_pc, pcn, m, mcn, s_pw_flow, node, ncn, nvt);
    const char* fail = NULL;
    if (!s_pw_pc) fail = "pc";
    else if (!s_pw_flow) fail = "flow";
    else if (!m) fail = "m==0";
    else if (!node) fail = "node==0";
    else if (!(node >= 0x04000000u && node < 0x1a000000u)) fail = "node not in arena";
    else if (!(nvt >= 0x01a3b000u && nvt < 0x01cfb000u)) fail = "[node] not in __DATA";
    if (fail) { s_pw_state = 2; fprintf(stderr, "[pw#] ABORT failed_check=%s\n", fail); }
    else s_pw_state = 1;
    fflush(stderr);
}

/* Entry-time argument capture for PlayFlow (0x0118f98a) itself. */
static int s_pfa_n = 0;

static void pfa_entry(X86Cpu* cpu) {
    if (s_pfa_n >= 16) return;
    if (!mp_ok(cpu->esp, 12u)) return;
    const uint32_t ret = MEM32(cpu->esp);
    const uint32_t w4  = MEM32(cpu->esp + 4u);
    const uint32_t w8  = MEM32(cpu->esp + 8u);
    s_pfa_n++;
    fprintf(stderr, "[pfa#] n=%d tick=%llu ret=0x%08x w4=0x%08x w8=0x%08x esp=0x%08x\n",
            s_pfa_n, (unsigned long long)g_bs_tick_count, ret, w4, w8, cpu->esp);
    fflush(stderr);
}

/* Bias-corrected entry capture. Our hook fires after the lifted shard has already pushed,
 * so the sentinel lands at [esp+8] instead of [esp]. Detect that and shift by +8. */
static int s_bz_n = 0;

static void bz_entry(X86Cpu* cpu, uint32_t fn, const char* nm) {
    if (s_bz_n >= 24) return;
    if (!mp_ok(cpu->esp, 24u)) return;
    uint32_t bias = 0u;
    if (MEM32(cpu->esp) == 0x0F1A5EEDu) bias = 0u;
    else if (MEM32(cpu->esp + 8u) == 0x0F1A5EEDu) bias = 8u;
    else if (MEM32(cpu->esp + 4u) == 0x0F1A5EEDu) bias = 4u;
    else bias = 0xFFFFFFFFu;   /* sentinel not visible -> frame unknown */
    const uint32_t ep = (bias == 0xFFFFFFFFu) ? cpu->esp : cpu->esp + bias;
    const uint32_t ret = mp_ok(ep, 12u) ? MEM32(ep) : 0u;
    const uint32_t a1  = mp_ok(ep + 4u, 4u) ? MEM32(ep + 4u) : 0u;
    const uint32_t a2  = mp_ok(ep + 8u, 4u) ? MEM32(ep + 8u) : 0u;
    s_bz_n++;
    fprintf(stderr, "[bz#] n=%d tick=%llu fn=0x%08x %s bias=+0x%x ret=0x%08x arg1=0x%08x arg2=0x%08x esp=0x%08x\n",
            s_bz_n, (unsigned long long)g_bs_tick_count, fn, nm,
            (bias == 0xFFFFFFFFu) ? 0xFFFu : bias, ret, a1, a2, cpu->esp);
    fflush(stderr);
}

/* Dump the canonical entry-stack records captured inside x86_call (bias-free). */
extern int g_bs_watch_n;
typedef struct { uint32_t fn, esp, tick, ret, a1, a2, a3; int used; } BsWatchRec;
extern BsWatchRec g_bs_watch[];
static int s_cw_done = 0;
static void cw_dump(const char* when) {
    fprintf(stderr, "[cw#] --- dump %s records=%d ---\n", when, g_bs_watch_n);
    for (int i = 0; i < g_bs_watch_n && i < 40; ++i) {
        const BsWatchRec* r = &g_bs_watch[i];
        fprintf(stderr, "[cw#] fn=0x%08x tick=%u ret=0x%08x arg1=0x%08x arg2=0x%08x arg3=0x%08x esp=0x%08x\n",
                r->fn, r->tick, r->ret, r->a1, r->a2, r->a3, r->esp);
    }
    fflush(stderr);
}


/* gate: resolve the virtual predicate at pc_vtable+0x2c8 (the movie-activation gate),
 * print pc->Player, then call it once with the Task-1 aligned frame. */
static uint32_t s_gt_pc = 0u;
static int s_gt_state = 0;   /* 0=wait 1=ready 2=done */
static volatile int s_gt_busy = 0;
static uint32_t s_gt_fn = 0u;

static void gt_capture(void) {
    const uint32_t gw = gw2_word(0x01c55b2cu);
    const uint32_t pl = (gw && mp_ok(gw + 0x3cu, 4u)) ? gw2_word(gw + 0x3cu) : 0u;
    const uint32_t dat = (pl && mp_ok(pl + 0x28u, 8u)) ? gw2_word(pl + 0x28u) : 0u;
    const uint32_t num = (pl && mp_ok(pl + 0x28u, 8u)) ? gw2_word(pl + 0x2cu) : 0u;
    for (uint32_t i = 0u; i < num && i < 64u && !s_gt_pc; ++i) {
        if (!dat || !mp_ok(dat + i * 4u, 4u)) break;
        const uint32_t a = gw2_word(dat + i * 4u);
        if (!a || !mp_ok(a + 0x24u, 20u)) continue;
        const uint32_t c = gw2_word(a + 0x20u);
        if (!c) continue;
        char cn[64]; cn[0] = '\0';
        ac_name(c, cn, sizeof(cn));
        if (strstr(cn, "PlayerController")) s_gt_pc = a;
    }
    if (!s_gt_pc) { fprintf(stderr, "[gt#] ABORT no XPlayerController\n"); fflush(stderr); s_gt_state = 2; return; }
    const uint32_t vt = mp_ok(s_gt_pc, 4u) ? gw2_word(s_gt_pc) : 0u;
    s_gt_fn = (vt && mp_ok(vt + 0x2c8u, 4u)) ? gw2_word(vt + 0x2c8u) : 0u;
    const uint32_t player = mp_ok(s_gt_pc + 0x2cu, 4u) ? gw2_word(s_gt_pc + 0x2cu) : 0u;
    char pcn[64]; pcn[0] = '\0';
    if (player && mp_ok(player + 0x20u, 4u)) {
        const uint32_t pcls = gw2_word(player + 0x20u);
        if (pcls && mp_ok(pcls + 0x18u, 4u)) ac_name(pcls, pcn, sizeof(pcn));
    }
    fprintf(stderr, "[gt#] pc=0x%08x vt=0x%08x fn=0x%08x sym=\"(see nm)\"\n", s_gt_pc, vt, s_gt_fn);
    fprintf(stderr, "[gt#] pc->Player(@+0x2c)=0x%08x cls_name=\"%s\"\n", player, pcn);
    s_gt_state = s_gt_fn ? 1 : 2;
    fflush(stderr);
}

/* [pf#] the verified one-shot: predict the branch before calling, count throws across the
 * call, and count each ladder rung. eax after the call is NOT a status. */
static uint32_t s_pf_pc = 0u, s_pf_flow = 0u, s_pf_node = 0u, s_pf_movie44 = 0u;
static int s_pf_state = 0;
static volatile int s_pf_busy = 0;
static volatile unsigned s_pf_ca6 = 0, s_pf_act = 0, s_pf_simple = 0, s_pf_c83e = 0;
static volatile unsigned s_pf_load = 0, s_pf_disp = 0, s_pf_adv = 0;
static uint32_t s_pf_simple_arg3 = 0u;
static int s_pf_ladder_end = 0;
static unsigned s_pf_throws_before = 0u, s_pf_throws_after = 0u;

/* Generic aligned guest call. args[] are pushed lowest-first, then the return sentinel, so at
 * entry [esp]=sentinel, [esp+4]=args[0], ... The pad is solved from the ACTUAL argument count.
 * Refuses (and returns 0) if the resulting esp is not 16-byte aligned. */
static int bs_guest_call(X86Cpu* cpu, uint32_t fn, const uint32_t* args, uint32_t nargs, uint32_t* out_eax) {
    const uint32_t sv = cpu->esp;
    const uint32_t fixed = (nargs + 1u) * 4u;
    const uint32_t nwords = ((sv - fixed) % 16u) / 4u;
    for (uint32_t pi = 0u; pi < nwords; ++pi) { cpu->esp -= 4u; MEM32(cpu->esp) = 0u; }
    for (uint32_t ai = nargs; ai > 0u; --ai) { cpu->esp -= 4u; MEM32(cpu->esp) = args[ai - 1u]; }
    cpu->esp -= 4u; MEM32(cpu->esp) = 0x0F1A5EEDu;
    if ((cpu->esp % 16u) != 0u) {
        fprintf(stderr, "[bi#] ALIGN-REFUSED fn=0x%08x esp%%16=%u\n", fn, (unsigned)(cpu->esp % 16u));
        cpu->esp = sv; fflush(stderr); return 0;
    }
    x86_call(cpu, fn);
    if (out_eax) *out_eax = cpu->eax;
    cpu->esp = sv;
    return 1;
}

static void pf_capture(void) {
    const uint32_t gw = gw2_word(0x01c55b2cu);
    const uint32_t pl = (gw && mp_ok(gw + 0x3cu, 4u)) ? gw2_word(gw + 0x3cu) : 0u;
    const uint32_t dat = (pl && mp_ok(pl + 0x28u, 8u)) ? gw2_word(pl + 0x28u) : 0u;
    const uint32_t num = (pl && mp_ok(pl + 0x28u, 8u)) ? gw2_word(pl + 0x2cu) : 0u;
    for (uint32_t i = 0u; i < num && i < 64u && !s_pf_pc; ++i) {
        if (!dat || !mp_ok(dat + i * 4u, 4u)) break;
        const uint32_t a = gw2_word(dat + i * 4u);
        if (!a || !mp_ok(a + 0x24u, 20u)) continue;
        const uint32_t c = gw2_word(a + 0x20u);
        if (!c) continue;
        char cn[64]; cn[0] = '\0';
        ac_name(c, cn, sizeof(cn));
        if (strstr(cn, "PlayerController")) s_pf_pc = a;
    }
    for (uint32_t a = 0x04000000u; a + 0x30u < 0x1a000000u && !s_pf_flow; a += 4u) {
        if (!mp_ok(a + 0x20u, 4u)) continue;
        const uint32_t vt = gw2_word(a);
        if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;
        if (!(gw2_word(a + 0x18u) & 0x000FFFFFu)) continue;
        char nm[64]; nm[0] = '\0';
        fo_name(a, nm, sizeof(nm));
        if (nm[0] && strcmp(nm, "InWorldMenuFlow") == 0) s_pf_flow = a;
    }
    if (!s_pf_pc || !s_pf_flow) {
        fprintf(stderr, "[pf#] ABORT pc=0x%08x flow=0x%08x\n", s_pf_pc, s_pf_flow);
        s_pf_state = 2; fflush(stderr); return;
    }
    s_pf_node = mp_ok(s_pf_flow + 0x2cu, 4u) ? gw2_word(s_pf_flow + 0x28u) : 0u;
    const uint32_t node_vt = (s_pf_node && mp_ok(s_pf_node, 4u)) ? gw2_word(s_pf_node) : 0u;
    s_pf_movie44 = (s_pf_node && mp_ok(s_pf_node + 0x48u, 4u)) ? gw2_word(s_pf_node + 0x44u) : 0u;
    fprintf(stderr, "[pf#] ABOUT pc=0x%08x flow=0x%08x node=0x%08x node_vt=0x%08x movie44=0x%08x\n",
            s_pf_pc, s_pf_flow, s_pf_node, node_vt, s_pf_movie44);
    if (!s_pf_movie44) {
        fprintf(stderr, "[pf#] PREDICT movie44==0 -> OnActivate takes FUN_011926e4, NO movie can be requested\n");
    } else {
        char mn[64]; mn[0] = '\0';
        if (mp_ok(s_pf_movie44 + 0x18u, 4u)) fo_name(s_pf_movie44, mn, sizeof(mn));
        char mcls[64]; mcls[0] = '\0';
        if (mp_ok(s_pf_movie44 + 0x20u, 4u)) {
            const uint32_t mc = gw2_word(s_pf_movie44 + 0x20u);
            if (mc && mp_ok(mc + 0x18u, 4u)) ac_name(mc, mcls, sizeof(mcls));
        }
        fprintf(stderr, "[pf#] PREDICT movie44 name=\"%s\" class=\"%s\"\n", mn, mcls);
    }
    s_pf_state = 1; fflush(stderr);
}

/* [se#] side-effect measurement: read memory state before the call and 30 ticks after, so the
 * dispatch can be seen even when no x86_call counter fires (thunk/explicit-sub blind spot). */
static int s_se_state = 0;
static int bs_guest_call(X86Cpu*, uint32_t, const uint32_t*, uint32_t, uint32_t*);
static uint32_t se_pc = 0, se_mgr = 0, se_flow = 0, se_node = 0;
static unsigned long long s_se_after_tick = 0ull;
static uint32_t se_d0 = 0, se_n0 = 0, se_f9c0 = 0, se_f28_0 = 0;
static uint32_t se_la0 = 0, se_lb0 = 0;
static char se_la_name[64], se_lb_name[64];

static void se_snapshot(const char* tag) {
    const uint32_t m = se_mgr;
    const uint32_t d = (m && mp_ok(m + 0x40u, 8u)) ? gw2_word(m + 0x40u) : 0u;
    const uint32_t n = (m && mp_ok(m + 0x40u, 8u)) ? gw2_word(m + 0x44u) : 0u;
    const uint32_t f9c = (se_flow && mp_ok(se_flow + 0xa0u, 4u)) ? gw2_word(se_flow + 0x9cu) : 0u;
    const uint32_t f28 = (se_flow && mp_ok(se_flow + 0x2cu, 4u)) ? gw2_word(se_flow + 0x28u) : 0u;
    fprintf(stderr, "[se#] %s mgr=0x%08x Data=0x%08x Num=%u flow9c=0x%08x flow28=0x%08x\n",
            tag, m, d, n, f9c, f28);
    const uint32_t eng = s_gfx_engine;
    if (eng) {
        const uint32_t la = eng + 0x124u, lb = eng + 0x178u;
        const uint32_t ca = (mp_ok(la, 8u)) ? gw2_word(la + 4u) : 0u;
        const uint32_t cb = (mp_ok(lb, 8u)) ? gw2_word(lb + 4u) : 0u;
        char na[64] = "", nb[64] = "";
        const uint32_t da = (mp_ok(la, 8u)) ? gw2_word(la) : 0u;
        const uint32_t db = (mp_ok(lb, 8u)) ? gw2_word(lb) : 0u;
        if (da && ca && mp_ok(da, 4u)) { const uint32_t m0 = gw2_word(da); if (m0 && mp_ok(m0 + 4u, 4u)) { const uint32_t fs = gw2_word(m0); if (fs) fo_name(fs, na, sizeof(na)); } }
        if (db && cb && mp_ok(db, 4u)) { const uint32_t m1 = gw2_word(db); if (m1 && mp_ok(m1 + 4u, 4u)) { const uint32_t fs = gw2_word(m1); if (fs) fo_name(fs, nb, sizeof(nb)); } }
        fprintf(stderr, "[se#] %s listA count=%u first=\"%s\" | listB count=%u first=\"%s\"\n", tag, ca, na, cb, nb);
    }
    fflush(stderr);
}

/* [fs#] catch a corrupt FString at the copy constructor's ENTRY: log only Data==0 && Num>0. */
static int s_fs_n = 0;
static volatile int s_fs_en = 0;

static void fs_entry(X86Cpu* cpu) {
    if (!s_fs_en || s_fs_n >= 8) return;
    if (!mp_ok(cpu->esp, 12u)) return;
    const uint32_t dst = MEM32(cpu->esp + 4u);
    const uint32_t src = MEM32(cpu->esp + 8u);
    const uint32_t ret = MEM32(cpu->esp);
    if (!src || src >= 0x1a000000u || !mp_ok(src + 12u, 4u)) return;
    const uint32_t sd = gw2_word(src);
    const int32_t  sn = (int32_t)gw2_word(src + 4u);
    const int32_t  sx = (int32_t)gw2_word(src + 8u);
    if (sd != 0u || sn <= 0) return;   /* only the corrupt case */
    s_fs_n++;
    uint32_t dd = 0u; int32_t dn = 0, dx = 0;
    if (dst && dst < 0x1a000000u && mp_ok(dst + 12u, 4u)) {
        dd = gw2_word(dst); dn = (int32_t)gw2_word(dst + 4u); dx = (int32_t)gw2_word(dst + 8u);
    }
    fprintf(stderr, "[fs#] n=%d tick=%llu src=0x%08x Data=0x%08x Num=%d Max=%d dst=0x%08x dstD=0x%08x dstN=%d dstX=%d ret=0x%08x\n",
            s_fs_n, (unsigned long long)g_bs_tick_count, src, sd, (int)sn, (int)sx, dst, dd, (int)dn, (int)dx, ret);
    fflush(stderr);
}

/* [scan#] find a corrupt FString by VALUE: {Data=0, Num=8, Max>=8}. No frame needed.
 * Bounds: arena window 0x04000000..0x1a000000, 4-byte step, capped at 8 hits.
 * Requested by the memcpy thunk via a flag so the scan runs exactly once, at the fault. */
volatile int g_bs_scan_req = 0;
static int g_bs_scan_done = 0;

void bs_scan_corrupt_fstring(void) {
    if (g_bs_scan_done) return;
    g_bs_scan_done = 1;
    int hits = 0;
    const uint32_t lo = 0x04000000u, hi = 0x1a000000u;
    for (uint32_t a = lo; a + 12u < hi && hits < 8; a += 4u) {
        if (!mp_ok(a, 12u)) continue;
        if (gw2_word(a) != 0u) continue;                 /* Data == 0 */
        if ((int32_t)gw2_word(a + 4u) != 8) continue;    /* Num == 8 */
        if ((int32_t)gw2_word(a + 8u) < 8) continue;     /* Max >= 8 */
        hits++;
        const uint32_t pre8 = mp_ok(a - 8u, 4u) ? gw2_word(a - 8u) : 0u;
        const uint32_t pre16 = mp_ok(a - 16u, 4u) ? gw2_word(a - 16u) : 0u;
        fprintf(stderr, "[scan#] a=0x%08x Data=0 Num=%d Max=%d pre8=0x%08x pre16=0x%08x\n",
                a, (int)gw2_word(a + 4u), (int)gw2_word(a + 8u), pre8, pre16);
        fprintf(stderr, "[scan#] around:");
        for (int k = -4; k < 12; ++k) {
            const uint32_t p = a + (uint32_t)(k * 4);
            if (!mp_ok(p, 4u)) { fprintf(stderr, " ??"); continue; }
            fprintf(stderr, " %08x", gw2_word(p));
        }
        fprintf(stderr, "\n");
        /* Try to name an owner: any nearby word that resolves to a class. */
        for (int k = -4; k < 12; ++k) {
            const uint32_t p = a + (uint32_t)(k * 4);
            if (!mp_ok(p, 4u)) continue;
            const uint32_t c = gw2_word(p);
            if (c < 0x04000000u || c >= 0x1a000000u) continue;
            if (!mp_ok(c + 0x18u, 4u)) continue;
            char cn[64]; cn[0] = '\0';
            ac_name(c, cn, sizeof(cn));
            if (cn[0]) {
                fprintf(stderr, "[scan#]   word[%+d] 0x%08x -> class_name=\"%s\"\n", k, c, cn);
            }
        }
    }
    fprintf(stderr, "[scan#] candidates=%d (bounds 0x%08x..0x%08x step=4, cap=8)\n", hits, lo, hi);
    fflush(stderr);
}

/* [src#] one register at the fault: cpu->ebx -> ecx -> [ecx+0xfc] = esi = the copy source. */
void bs_src_probe(X86Cpu* cpu) {
    const uint32_t ebx = cpu->ebx;
    const uint32_t ecx = (ebx && mp_ok(ebx, 4u)) ? gw2_word(ebx) : 0u;
    const uint32_t esi = (ecx && mp_ok(ecx + 0xfcu, 4u)) ? gw2_word(ecx + 0xfcu) : 0u;
    fprintf(stderr, "[src#] ebx=0x%08x [ebx]=0x%08x [[ebx]+0xfc]=0x%08x\n", ebx, ecx, esi);
    const int ebx_vt = (ebx >= 0x01a3b000u && ebx < 0x01cfb000u);
    const int ecx_vt = (ecx >= 0x01a3b000u && ecx < 0x01cfb000u);
    fprintf(stderr, "[src#] ranges: __DATA vtable 0x1a3b000..0x1cfb000 | ebx_in_data=%d ecx_in_data=%d\n", ebx_vt, ecx_vt);
    if (ebx && ebx < 0x1a000000u && mp_ok(ebx + 0x24u, 4u)) {
        const uint32_t c = gw2_word(ebx + 0x20u);
        char cn[64]; cn[0] = '\0';
        if (c && mp_ok(c + 0x18u, 4u)) ac_name(c, cn, sizeof(cn));
        fprintf(stderr, "[src#] ebx_obj class=0x%08x cls_name=\"%s\" vt=0x%08x\n", c, cn, gw2_word(ebx));
    }
    if (ecx && ecx < 0x1a000000u && mp_ok(ecx + 0x24u, 4u)) {
        const uint32_t c2 = gw2_word(ecx + 0x20u);
        char cn2[64]; cn2[0] = '\0';
        if (c2 && mp_ok(c2 + 0x18u, 4u)) ac_name(c2, cn2, sizeof(cn2));
        fprintf(stderr, "[src#] ecx_obj class=0x%08x cls_name=\"%s\" vt=0x%08x\n", c2, cn2, gw2_word(ecx));
    }
    if (esi && esi < 0x1a000000u && mp_ok(esi + 12u, 4u)) {
        fprintf(stderr, "[src#] esi_str Data=0x%08x Num=%d Max=%d\n",
                gw2_word(esi), (int)gw2_word(esi + 4u), (int)gw2_word(esi + 8u));
    } else {
        fprintf(stderr, "[src#] esi=0x%08x not a readable string object\n", esi);
    }
    fflush(stderr);
}

/* [mx#] live census of the options/main menu objects: vtable 0x01b6ae28 (UXMainMenu) or
 * byte [+0x89] == 1. Read-only; no guest calls. */
static int s_mx_done = 0;

static void mx_census(void) {
    int n = 0, n_vt = 0, n_b89 = 0, live = 0;
    for (uint32_t a = 0x04000000u; a + 0x300u < 0x1a000000u; a += 4u) {
        if (!mp_ok(a + 0x24u, 4u)) continue;
        const uint32_t vt = gw2_word(a);
        const uint32_t b89 = MEM8(a + 0x89u);
        /* Only the vtable match is a real filter: a bare byte==1 test matches ~654k
         * arbitrary arena bytes, which is noise, not objects. */
        if (vt != 0x01b6ae28u) continue;
        if (vt == 0x01b6ae28u) n_vt++;
        if (b89 == 1u) n_b89++;
        if (n >= 12) continue;
        n++;
        char cn[64]; cn[0] = '\0';
        uint32_t cls = 0u;
        if (mp_ok(a + 0x24u, 4u)) { cls = gw2_word(a + 0x20u); if (cls && mp_ok(cls + 0x18u, 4u)) ac_name(cls, cn, sizeof(cn)); }
        const uint32_t f208 = mp_ok(a + 0x20cu, 4u) ? gw2_word(a + 0x208u) : 0u;
        const uint32_t f210 = mp_ok(a + 0x214u, 4u) ? gw2_word(a + 0x210u) : 0u;
        char c208[64]; c208[0] = '\0';
        char c210[64]; c210[0] = '\0';
        if (f208 && f208 < 0x1a000000u && mp_ok(f208 + 0x24u, 4u)) {
            const uint32_t c1 = gw2_word(f208 + 0x20u);
            if (c1 && mp_ok(c1 + 0x18u, 4u)) ac_name(c1, c208, sizeof(c208));
        }
        if (f210 && f210 < 0x1a000000u && mp_ok(f210 + 0x24u, 4u)) {
            const uint32_t c2 = gw2_word(f210 + 0x20u);
            if (c2 && mp_ok(c2 + 0x18u, 4u)) ac_name(c2, c210, sizeof(c210));
        }
        fprintf(stderr, "[mx#] obj=0x%08x vt=0x%08x cls=\"%s\" b89=%u f208=0x%08x f208_cls=\"%s\" f210=0x%08x f210_cls=\"%s\"\n",
                a, vt, cn, b89, f208, c208, f210, c210);
        if (b89 == 1u) live++;
    }
    fprintf(stderr, "[mx#] count_vt_1b6ae28=%d printed=%d b89eq1_raw=%d\n", n_vt, n, n_b89);
    if (!n_vt) fprintf(stderr, "[mx#] NO live instance of vtable 0x01b6ae28 at this tick\n");
    fflush(stderr);
}

/* [lv#] runtime check of the level's Main_Sequence. Read-only. */
static int s_lv_done = 0;

static void lv_check(void) {
    const uint32_t gw = gw2_word(0x01c55b2cu);
    const uint32_t pl = (gw && mp_ok(gw + 0x3cu, 4u)) ? gw2_word(gw + 0x3cu) : 0u;
    fprintf(stderr, "[lv#] world=0x%08x persistentlevel=0x%08x\n", gw, pl);
    if (!pl || !mp_ok(pl + 0x130u, 4u)) { fprintf(stderr, "[lv#] level unreadable\n"); fflush(stderr); return; }
    {
        char cn[64]; cn[0] = '\0';
        const uint32_t c = gw2_word(pl + 0x20u);
        if (c && mp_ok(c + 0x18u, 4u)) ac_name(c, cn, sizeof(cn));
        char on[64]; on[0] = '\0'; fo_name(pl, on, sizeof(on));
        fprintf(stderr, "[lv#] level clsp=0x%08x cls=\"%s\" name=\"%s\"\n", c, cn, on);
    }
    fprintf(stderr, "[lv#] dwords +0x110..+0x134:");
    for (uint32_t o = 0x110u; o <= 0x134u; o += 4u) fprintf(stderr, " %08x", gw2_word(pl + o));
    fprintf(stderr, "\n");
    const uint32_t seq = gw2_word(pl + 0x124u);
    const uint32_t at118 = gw2_word(pl + 0x118u);
    const uint32_t at120 = gw2_word(pl + 0x120u);
    const uint32_t at128 = gw2_word(pl + 0x128u);
    fprintf(stderr, "[lv#] +0x118=0x%08x +0x120=0x%08x +0x124=0x%08x +0x128=0x%08x\n", at118, at120, seq, at128);
    if (seq && seq < 0x1a000000u && mp_ok(seq + 0x24u, 4u)) {
        char sn[64]; sn[0] = '\0'; fo_name(seq, sn, sizeof(sn));
        char sc[64]; sc[0] = '\0';
        const uint32_t scp = gw2_word(seq + 0x20u);
        if (scp && mp_ok(scp + 0x18u, 4u)) ac_name(scp, sc, sizeof(sc));
        fprintf(stderr, "[lv#] SEQ obj=0x%08x name=\"%s\" cls=\"%s\" vt=0x%08x\n", seq, sn, sc, mp_ok(seq,4u)?gw2_word(seq):0u);
        fprintf(stderr, "[lv#] SEQ +0x40=0x%08x +0x44=0x%08x +0x48=0x%08x +0x4c=0x%08x +0x50=0x%08x\n",
                mp_ok(seq+0x54u,4u)?gw2_word(seq+0x40u):0u, mp_ok(seq+0x54u,4u)?gw2_word(seq+0x44u):0u,
                mp_ok(seq+0x54u,4u)?gw2_word(seq+0x48u):0u, mp_ok(seq+0x54u,4u)?gw2_word(seq+0x4cu):0u,
                mp_ok(seq+0x54u,4u)?gw2_word(seq+0x50u):0u);
    } else {
        fprintf(stderr, "[lv#] +0x124 -> 0x%08x does NOT resolve to a heap object\n", seq);
    }
    fflush(stderr);
}

/* [sq#] census live Sequence objects by CLASS (no serial offsets). */
static int s_sq_done = 0;

static void sq_census(void) {
    int n = 0;
    for (uint32_t a = 0x04000000u; a + 0x60u < 0x1a000000u; a += 4u) {
        if (!mp_ok(a + 0x24u, 4u)) continue;
        const uint32_t vt = gw2_word(a);
        if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;
        const uint32_t cp = gw2_word(a + 0x20u);
        if (!cp || cp < 0x04000000u || cp >= 0x1a000000u) continue;
        char cn[64]; cn[0] = '\0';
        ac_name(cp, cn, sizeof(cn));
        if (!cn[0]) continue;
        if (strcmp(cn, "Sequence") != 0 && strcmp(cn, "XSequence") != 0) continue;
        n++;
        if (n > 12) continue;
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        const uint32_t lo = (a >= 0x04000000u && a < 0x1a000000u);
        fprintf(stderr, "[sq#] obj=0x%08x cls=\"%s\" name=\"%s\" vt=0x%08x arena=%d\n", a, cn, on, vt, lo);
        fprintf(stderr, "[sq#]   win:");
        for (int k = 0; k < 16; ++k) {
            if (!mp_ok(a + (uint32_t)k * 4u, 4u)) break;
            fprintf(stderr, " %08x", gw2_word(a + (uint32_t)k * 4u));
        }
        fprintf(stderr, "\n");
    }
    fprintf(stderr, "[sq#] live Sequence objects: %d\n", n);
    fflush(stderr);
}

/* [kn#] find live XSeqAct_PlayScreenFlow / SeqEvent_SequenceActivated nodes and their flow ref. */
static int s_kn_done = 0;

static int bs_cls_is(uint32_t obj, const char* want, char* out, size_t cap) {
    out[0] = '\0';
    if (!obj || !mp_ok(obj + 0x24u, 4u)) return 0;
    const uint32_t cp = gw2_word(obj + 0x20u);
    if (!cp || !mp_ok(cp + 0x18u, 4u)) return 0;
    ac_name(cp, out, cap);
    return out[0] && strcmp(out, want) == 0;
}

static void kn_census(void) {
    int n_act = 0, n_ev = 0, n_flowref = 0;
    for (uint32_t a = 0x04000000u; a + 0x124u < 0x1a000000u; a += 4u) {
        if (!mp_ok(a + 0x24u, 4u)) continue;
        const uint32_t vt = gw2_word(a);
        if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;
        char cn[64]; cn[0] = '\0';
        if (!mp_ok(a + 0x20u, 4u)) continue;
        const uint32_t cp = gw2_word(a + 0x20u);
        if (!cp || cp < 0x04000000u || cp >= 0x1a000000u) continue;
        ac_name(cp, cn, sizeof(cn));
        if (!cn[0]) continue;
        const int is_act = (strcmp(cn, "XSeqAct_PlayScreenFlow") == 0);
        const int is_ev  = (strcmp(cn, "SeqEvent_SequenceActivated") == 0);
        if (!is_act && !is_ev) continue;
        if (is_act) n_act++; else n_ev++;
        if ((n_act + n_ev) > 10) continue;
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        fprintf(stderr, "[kn#] obj=0x%08x cls=\"%s\" name=\"%s\" in_arena=%d\n",
                a, cn, on, (a >= 0x04000000u && a < 0x1a000000u) ? 1 : 0);
        if (is_act) {
            /* scan the first 0x120 bytes for a dword resolving to an XScreenFlow object */
            int found = 0;
            for (uint32_t o = 0u; o < 0x120u; o += 4u) {
                if (!mp_ok(a + o, 4u)) break;
                const uint32_t v = gw2_word(a + o);
                if (v < 0x04000000u || v >= 0x1a000000u) continue;
                char fc[64]; fc[0] = '\0';
                if (!bs_cls_is(v, "XScreenFlow", fc, sizeof(fc))) continue;
                char fn2[64]; fn2[0] = '\0'; fo_name(v, fn2, sizeof(fn2));
                fprintf(stderr, "[kn#]   FLOWREF at node+0x%03x = 0x%08x cls=\"%s\" name=\"%s\"\n",
                        o, v, fc, fn2);
                found = 1; n_flowref++;
            }
            if (!found) fprintf(stderr, "[kn#]   NO ScreenFlow reference found in node+0x00..0x120\n");
            fprintf(stderr, "[kn#]   win:");
            for (int k = 0; k < 24; ++k) fprintf(stderr, " %08x", gw2_word(a + (uint32_t)k * 4u));
            fprintf(stderr, "\n");
        }
    }
    fprintf(stderr, "[kn#] XSeqAct_PlayScreenFlow=%d SeqEvent_SequenceActivated=%d flowrefs=%d\n", n_act, n_ev, n_flowref);
    fflush(stderr);
}

/* [pc#] plain-boot counters. No guest calls. Each target logs first hit and a total. */
static volatile unsigned c_1d180c = 0u, c_8f98a = 0u, c_34ece = 0u, c_2688 = 0u, c_5ca20c = 0u;
static volatile unsigned c_postinit = 0u, c_3ca6 = 0u, c_1b060 = 0u, c_2c83e = 0u;
extern volatile unsigned g_av_chk, g_av_act, g_av_col, g_av_tc;
extern volatile unsigned long long g_av_chk_t;
volatile unsigned g_bs_p1_a4_hits = 0u;
extern volatile unsigned g_t3_uw, g_t3_isl;
volatile uint32_t g_ip_ret; volatile int g_ip_armed;
extern volatile unsigned g_bs_swap_count;
/* The eight unsymbolised USequence virtuals (vtable 0x01b34858 slots +0xa8..+0xc8):
 * activation/push/pop/update candidates. Counting them shows whether ANY sequence
 * method beyond Initialize/PostInitialize ever runs. */
static volatile unsigned c_seq[8] = {0,0,0,0,0,0,0,0};
static const uint32_t k_seq_fn[8] = {
    0x00c25722u, 0x00c2399eu, 0x00c25afeu, 0x00c25b6eu,
    0x00c23f1au, 0x00c248ccu, 0x00c24b0eu, 0x00c34fdcu
};
static volatile unsigned long long t_seq[8] = {0,0,0,0,0,0,0,0};
static volatile unsigned long long t_postinit = 0ull, t_3ca6 = 0ull, t_1b060 = 0ull, t_2c83e = 0ull;
static volatile unsigned long long t_1d180c = 0ull, t_8f98a = 0ull, t_34ece = 0ull, t_2688 = 0ull, t_5ca20c = 0ull;
static char nm_5ca20c[128];

static void pc_bump(volatile unsigned* c, volatile unsigned long long* t, const char* which, uint32_t fn) {
    const unsigned long long now = (unsigned long long)g_bs_tick_count;
    if (__atomic_fetch_add(c, 1u, __ATOMIC_RELAXED) == 0u) {
        *t = now;
        fprintf(stderr, "[pc#] FIRST %s fn=0x%08x tick=%llu\n", which, fn, now);
        fflush(stderr);
    }
}

/* [fc#] first-boot screen flow census. Filters the live object walk by class name. */
static int s_fc_done = 0;
/* R20: a family matches its UX* (script-side) OR X* (runtime) spelling, case-sensitively. */
static const char* const k_fc_fams[] = {
    "UXCertUtilityScreen", "UXPressStartScreen", "UXMainMenu",
    "UXSinglePlayerMenu", "UXScreenManager"
};
static const char* const k_fc_alts[] = {
    "XCertUtilityScreen", "XPressStartScreen", "XMainMenu",
    "XSinglePlayerMenu", "XScreenManager"
};

/* Names seen whose class contains Screen or Menu - collected once, printed as a census. */
static int s_fc_names_n = 0;
static char s_fc_names[512][48];
static int s_fc_names_cnt[512];

static void fc_note_name(const char* cn) {
    for (int k = 0; k < s_fc_names_n; ++k) {
        if (strcmp(s_fc_names[k], cn) == 0) { s_fc_names_cnt[k]++; return; }
    }
    if (s_fc_names_n >= 512) return;
    strncpy(s_fc_names[s_fc_names_n], cn, sizeof(s_fc_names[0]) - 1);
    s_fc_names[s_fc_names_n][sizeof(s_fc_names[0]) - 1] = '\0';
    s_fc_names_cnt[s_fc_names_n] = 1;
    s_fc_names_n++;
}

static void fc_census(void) {
    int counts[5] = {0,0,0,0,0};
    uint32_t mgr_obj = 0u;
    for (uint32_t a = 0x04000000u; a + 0x60u < 0x1a000000u; a += 4u) {
        if (!mp_ok(a + 0x24u, 4u)) continue;
        const uint32_t vt = gw2_word(a);
        if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;
        const uint32_t cp = gw2_word(a + 0x20u);
        if (!cp || cp < 0x04000000u || cp >= 0x1a000000u) continue;
        char cn[64]; cn[0] = '\0';
        ac_name(cp, cn, sizeof(cn));
        if (!cn[0]) continue;
        /* Collect every Screen/Menu class name once, by count. */
        if (strstr(cn, "Screen") || strstr(cn, "Menu")) fc_note_name(cn);
        int fam = -1;
        for (int k = 0; k < 5; ++k) {
            if (strcmp(cn, k_fc_fams[k]) == 0 || strcmp(cn, k_fc_alts[k]) == 0) { fam = k; break; }
        }
        if (fam < 0) continue;
        counts[fam]++;
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        /* live is derived from the OBJECT, not the loop bounds:
         *   name_default - CDOs/archetypes are named Default__<Class>
         *   in_arena     - live instances sit in the arena heap window
         * live=1 only when both agree. */
        const int name_default = (strncmp(on, "Default__", 9) == 0) ? 1 : 0;
        const int in_arena = (a >= 0x04000000u && a < 0x1a000000u) ? 1 : 0;
        const int live = (!name_default && in_arena) ? 1 : 0;
        fprintf(stderr, "[fc#] obj=0x%08x cls=\"%s\" name=\"%s\" live=%d name_default=%d in_arena=%d\n",
                a, cn, on, live, name_default, in_arena);
        /* Critical 2: pick the first NON-CDO manager, never Default__. */
        if (fam == 4 && !mgr_obj && live) mgr_obj = a;
    }
    for (int k = 0; k < 5; ++k)
        fprintf(stderr, "[fc#] count %-22s %d  (also matches %s)\n", k_fc_fams[k], counts[k], k_fc_alts[k]);
    fprintf(stderr, "[fc#] distinct Screen/Menu CLASSES (not objects): %d\n", s_fc_names_n);
    {
        int shown = 0;
        for (int k = 0; k < s_fc_names_n && shown < 40; ++k, ++shown)
            fprintf(stderr, "[fc#] name=\"%s\" count=%d\n", s_fc_names[k], s_fc_names_cnt[k]);
    }
    if (mgr_obj) {
        fprintf(stderr, "[fc#] mgr=0x%08x cur=0x%08x cur_cls=\"\" timer=0x%08x\n",
                mgr_obj, gw2_word(mgr_obj + 0x40u), gw2_word(mgr_obj + 0x44u));
        fprintf(stderr, "[fc#] mgr win (unidentified):");
        for (int k = 0; k < 16; ++k) {
            if (!mp_ok(mgr_obj + (uint32_t)k * 4u, 4u)) break;
            fprintf(stderr, " %08x", gw2_word(mgr_obj + (uint32_t)k * 4u));
        }
        fprintf(stderr, "\n");
    } else {
        fprintf(stderr, "[fc#] mgr=NONE(no live manager)\n");
    }
    fflush(stderr);
}

/* [ar#] sample the live XScreenManager's +0x30 / +0x40 arrays at fixed ticks. */
static const unsigned long long k_ar_ticks[] = {1ull, 10ull, 60ull, 200ull};
static uint32_t s_ar_mgrs[2] = {0u, 0u};
static int s_ar_found = 0;

static void ar_find(void) {
    for (uint32_t a = 0x04000000u; a + 0xb4u < 0x1a000000u && s_ar_found < 2; a += 4u) {
        if (!mp_ok(a + 0x24u, 4u)) continue;
        if (gw2_word(a) != 0x01b85f48u) continue;   /* XScreenManager vtable */
        const uint32_t cp = gw2_word(a + 0x20u);
        if (!cp || !mp_ok(cp + 0x18u, 4u)) continue;
        char cn[64]; cn[0] = '\0';
        ac_name(cp, cn, sizeof(cn));
        if (strcmp(cn, "XScreenManager") != 0) continue;
        /* skip CDOs by name */
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        if (strncmp(on, "Default__", 9) == 0) continue;
        s_ar_mgrs[s_ar_found++] = a;
    }
}

static void ar_sample(unsigned long long t) {
    if (!s_ar_found) ar_find();
    for (int k = 0; k < s_ar_found; ++k) {
        const uint32_t m = s_ar_mgrs[k];
        if (!mp_ok(m + 0xb4u, 4u)) continue;
        const uint32_t d30 = gw2_word(m + 0x30u), n30 = gw2_word(m + 0x34u), x30 = gw2_word(m + 0x38u);
        const uint32_t d40 = gw2_word(m + 0x40u), n40 = gw2_word(m + 0x44u), x40 = gw2_word(m + 0x48u);
        const uint32_t b0 = gw2_word(m + 0xb0u);
        fprintf(stderr, "[ar#] t=%llu mgr=0x%08x m30=(0x%08x,%u,%u) m40=(0x%08x,%u,%u) b0=0x%08x\n",
                t, m, d30, n30, x30, d40, n40, x40, b0);
        if (n40 && d40 && mp_ok(d40, 12u))
            fprintf(stderr, "[ar#]   m40[0]= %08x %08x %08x\n", gw2_word(d40), gw2_word(d40 + 4u), gw2_word(d40 + 8u));
        if (n30 && d30 && mp_ok(d30, 12u))
            fprintf(stderr, "[ar#]   m30[0]= %08x %08x %08x (layout unidentified)\n", gw2_word(d30), gw2_word(d30 + 4u), gw2_word(d30 + 8u));
    }
    fflush(stderr);
}

/* [lv2#] does the live ULevel hold sequences, and at which offset? */
static int s_lv2_done = 0;

static void lv2_probe(void) {
    const uint32_t gw = gw2_word(0x01c55b2cu);
    uint32_t pl = 0u;
    if (!gw || !mp_ok(gw + 0x3cu, 4u)) { fprintf(stderr, "[lv2#] no world\n"); fflush(stderr); return; }
    pl = gw2_word(gw + 0x3cu);
    fprintf(stderr, "[lv2#] world=0x%08x persistentlevel=0x%08x\n", gw, pl);
    if (!pl || !mp_ok(pl + 0x204u, 4u)) { fprintf(stderr, "[lv2#] level unreadable\n"); fflush(stderr); return; }
    {
        char cn[64]; cn[0] = '\0';
        const uint32_t cp = gw2_word(pl + 0x20u);
        if (cp && mp_ok(cp + 0x18u, 4u)) ac_name(cp, cn, sizeof(cn));
        char on[64]; on[0] = '\0'; fo_name(pl, on, sizeof(on));
        fprintf(stderr, "[lv2#] level cls=\"%s\" name=\"%s\"\n", cn, on);
        if (strcmp(cn, "Level") != 0) { fprintf(stderr, "[lv2#] not a Level - abort\n"); fflush(stderr); return; }
    }
    int hits = 0;
    for (uint32_t off = 0u; off + 12u <= 0x200u; off += 4u) {
        if (!mp_ok(pl + off, 12u)) break;
        const uint32_t d = gw2_word(pl + off), n = gw2_word(pl + off + 4u), x = gw2_word(pl + off + 8u);
        if (n == 0u || n > 4096u) continue;
        if (!d || d < 0x04000000u || d >= 0x1a000000u) continue;
        if (x < n) continue;
        /* Data[0]..Data[n-1] should be pointers; Data[0] should resolve to class Sequence */
        if (!mp_ok(d, 4u)) continue;
        const uint32_t e0 = gw2_word(d);
        if (!e0 || e0 < 0x04000000u || e0 >= 0x1a000000u) continue;
        char ec[64]; ec[0] = '\0';
        const uint32_t ecp = mp_ok(e0 + 0x24u, 4u) ? gw2_word(e0 + 0x20u) : 0u;
        if (ecp && mp_ok(ecp + 0x18u, 4u)) ac_name(ecp, ec, sizeof(ec));
        if (strcmp(ec, "Sequence") != 0) continue;
        char en[64]; en[0] = '\0'; fo_name(e0, en, sizeof(en));
        hits++;
        fprintf(stderr, "[lv2#] off=0x%03x Data=0x%08x Num=%u Max=%u first=\"%s\"\n", off, d, n, x, en);
    }
    if (!hits) fprintf(stderr, "[lv2#] NO TArray-of-Sequence candidate in level+0x000..0x200\n");
    fprintf(stderr, "[lv2#] candidates=%d\n", hits);
    fflush(stderr);
}

/* [ev#] the Menu-owned SeqEvent_SequenceActivated, its link state, and the flow node. */
static int s_ev_done = 0;

static int ev_cls_is(uint32_t o, const char* want, char* out, size_t cap) {
    out[0] = '\0';
    if (!o || !mp_ok(o + 0x24u, 4u)) return 0;
    /* Require a real UObject: [0] must be a __DATA vtable. Without this guard a plain
     * struct whose +0x20 happens to resolve to the class name passes as an object. */
    const uint32_t vvt = gw2_word(o);
    if (vvt < 0x01a3b000u || vvt > 0x01cfb000u) return 0;
    const uint32_t cp = gw2_word(o + 0x20u);
    if (!cp || !mp_ok(cp + 0x18u, 4u)) return 0;
    ac_name(cp, out, cap);
    return out[0] && strcmp(out, want) == 0;
}

static void ev_window(const char* tag, uint32_t o) {
    fprintf(stderr, "[ev#] %s=0x%08x win:", tag, o);
    for (int k = 0; k < 32; ++k) {
        if (!mp_ok(o + (uint32_t)k * 4u, 4u)) break;
        fprintf(stderr, "\n[ev#]    +0x%03x = %08x", k * 4, gw2_word(o + (uint32_t)k * 4u));
    }
    fprintf(stderr, "\n");
}

static void ev_probe(void) {
    uint32_t menu = 0u, ev_cdo = 0u, act = 0u, act_cdo = 0u;
    for (uint32_t a = 0x04000000u; a + 0x80u < 0x1a000000u; a += 4u) {
        if (!mp_ok(a + 0x24u, 4u)) continue;
        const uint32_t vt = gw2_word(a);
        if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;
        char cn[64]; cn[0] = '\0';
        if (!mp_ok(a + 0x20u, 4u)) continue;
        const uint32_t cp = gw2_word(a + 0x20u);
        if (!cp || cp < 0x04000000u || cp >= 0x1a000000u) continue;
        ac_name(cp, cn, sizeof(cn));
        if (!cn[0]) continue;
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        const int isdef = (strncmp(on, "Default__", 9) == 0);
        if (strcmp(cn, "Sequence") == 0 && strcmp(on, "Menu") == 0 && !menu) menu = a;
        if (strcmp(cn, "SeqEvent_SequenceActivated") == 0 && isdef && !ev_cdo) ev_cdo = a;
        if (strcmp(cn, "XSeqAct_PlayScreenFlow") == 0) {
            if (isdef && !act_cdo) act_cdo = a;
            else if (!isdef && !act) act = a;
        }
    }
    fprintf(stderr, "[ev#] menu=0x%08x ev_cdo=0x%08x act=0x%08x act_cdo=0x%08x\n", menu, ev_cdo, act, act_cdo);

    /* find the event whose first 0x60 bytes contain the Menu pointer */
    uint32_t ev = 0u; uint32_t ev_off = 0u;
    if (menu) {
        for (uint32_t a = 0x04000000u; a + 0x64u < 0x1a000000u && !ev; a += 4u) {
            if (!mp_ok(a + 0x24u, 4u)) continue;
            char cn[64]; cn[0] = '\0';
            if (!ev_cls_is(a, "SeqEvent_SequenceActivated", cn, sizeof(cn))) continue;
            char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
            if (strncmp(on, "Default__", 9) == 0) continue;
            for (uint32_t off = 0u; off < 0x60u; off += 4u) {
                if (mp_ok(a + off, 4u) && gw2_word(a + off) == menu) { ev = a; ev_off = off; break; }
            }
        }
    }
    if (ev) {
        fprintf(stderr, "[ev#] event=0x%08x parent=0x%08x parent_name=\"Menu\" at=+0x%03x\n", ev, menu, ev_off);
        char vcn[64]; vcn[0] = '\0';
        if (!ev_cls_is(ev, "SeqEvent_SequenceActivated", vcn, sizeof(vcn)))
            fprintf(stderr, "[ev#] WARNING candidate 0x%08x does NOT re-validate as SeqEvent_SequenceActivated\n", ev);
        fprintf(stderr, "[ev#] event vt=0x%08x [ev+0x20]=0x%08x resolves_cls=\"%s\"\n",
                gw2_word(ev), mp_ok(ev+0x24u,4u)?gw2_word(ev+0x20u):0u, vcn);
    }
    else    fprintf(stderr, "[ev#] NO live SeqEvent_SequenceActivated references Menu in +0x00..0x60\n");
    if (ev) ev_window("event", ev);
    if (ev_cdo) ev_window("ev_cdo", ev_cdo);
    if (act) ev_window("act", act);
    if (act_cdo) ev_window("act_cdo", act_cdo);
    fflush(stderr);
}

/* [lk#] census: do live USequenceObjects have populated output-link triples (+0x4c/50/54)? */
static int s_lk_done = 0;

static int lk_is_seqcls(const char* cn) {
    if (strcmp(cn, "Sequence") == 0) return 1;
    if (strncmp(cn, "SeqAct_", 7) == 0) return 1;
    if (strncmp(cn, "SeqEvent_", 9) == 0) return 1;
    if (strncmp(cn, "SeqCond_", 8) == 0) return 1;
    if (strncmp(cn, "XSeqAct_", 8) == 0) return 1;
    return 0;
}

static void lk_census(void) {
    unsigned total = 0u, with = 0u, without = 0u, cdos = 0u, cdo_with = 0u, cdo_without = 0u;
    int printed = 0;
    uint32_t best1 = 0u, best2 = 0u; uint32_t bestn1 = 0u, bestn2 = 0u;
    for (uint32_t a = 0x04000000u; a + 0x80u < 0x1a000000u; a += 4u) {
        if (!mp_ok(a + 0x58u, 4u)) continue;
        const uint32_t vt = gw2_word(a);
        if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;   /* __DATA vtable guard */
        const uint32_t cp = gw2_word(a + 0x20u);
        if (!cp || cp < 0x04000000u || cp >= 0x1a000000u) continue;
        char cn[64]; cn[0] = '\0';
        ac_name(cp, cn, sizeof(cn));
        if (!cn[0] || !lk_is_seqcls(cn)) continue;
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        const int isdef = (strncmp(on, "Default__", 9) == 0);
        const uint32_t d = gw2_word(a + 0x40u);
        const uint32_t n = gw2_word(a + 0x4cu);
        const uint32_t x = gw2_word(a + 0x50u);
        if (isdef) {
            cdos++;
            if (n > 0u) cdo_with++; else cdo_without++;
            continue;
        }
        total++;
        if (n > 0u) with++; else without++;
        if (n > bestn1) { best2 = best1; bestn2 = bestn1; best1 = a; bestn1 = n; }
        else if (n > bestn2) { best2 = a; bestn2 = n; }
        if (printed < 20) {
            printed++;
            fprintf(stderr, "[lk#] obj=0x%08x cls=\"%s\" Data=0x%08x Num=%u Max=%u\n", a, cn, d, n, x);
        }
    }
    fprintf(stderr, "[lk#] total=%u with_links=%u without=%u\n", total, with, without);
    fprintf(stderr, "[lk#] cdos=%u cdo_with_links=%u cdo_without=%u\n", cdos, cdo_with, cdo_without);
    fprintf(stderr, "[lk#] note: printed=%d of total=%u (capped at 20)\n", printed, total);
    { uint32_t bs[2] = {best1, best2};
      for (int q = 0; q < 2; ++q) {
        const uint32_t o = bs[q];
        if (!o) continue;
        fprintf(stderr, "[lk#] BIG%s obj=0x%08x win:", q ? "2" : "1", o);
        for (int k = 0; k < 32; ++k) fprintf(stderr, " %08x", gw2_word(o + (uint32_t)k * 4u));
        fprintf(stderr, "\n");
      } }
    fflush(stderr);
}

/* [tr#] walk the Main_Sequence tree via SequenceObjects - valid pointers by construction. */
static int s_tr_done = 0;
static uint32_t s_tr_seen[256]; static int s_tr_nseen = 0;
static int s_tr_walked = 0, s_tr_verified = 0, s_tr_unverified = 0, s_tr_with = 0, s_tr_without = 0;

static int tr_visited(uint32_t o) {
    for (int i = 0; i < s_tr_nseen; ++i) if (s_tr_seen[i] == o) return 1;
    if (s_tr_nseen < 256) s_tr_seen[s_tr_nseen++] = o;
    return 0;
}

static void tr_walk(uint32_t seq, int depth) {
    if (depth > 4 || s_tr_walked >= 200) return;
    if (!seq || !mp_ok(seq + 0x58u, 4u)) return;
    /* Find the SequenceObjects array: a triple (Data,Num,Max) whose Data[0..] are heap ptrs
     * resolving to SequenceObject classes. Search the object's first 0x120 bytes. */
    uint32_t arr_d = 0u, arr_n = 0u; uint32_t arr_off = 0u;
    for (uint32_t off = 0x20u; off + 12u <= 0x120u && !arr_d; off += 4u) {
        const uint32_t d = gw2_word(seq + off), n = gw2_word(seq + off + 4u), x = gw2_word(seq + off + 8u);
        if (n == 0u || n > 512u || x < n) continue;
        if (!d || d < 0x04000000u || d >= 0x1a000000u) continue;
        const uint32_t e0 = gw2_word(d);
        if (!e0 || e0 < 0x04000000u || e0 >= 0x1a000000u) continue;
        /* element must look like a UObject: [0] a __DATA vtable, [+0x20] a heap class ptr */
        const uint32_t vt = gw2_word(e0);
        if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;
        const uint32_t cp = gw2_word(e0 + 0x20u);
        if (!cp || cp < 0x04000000u || cp >= 0x1a000000u) continue;
        arr_d = d; arr_n = n; arr_off = off;
    }
    if (!arr_d) {
        fprintf(stderr, "[tr#] seq=0x%08x NO SequenceObjects array found; win:", seq);
        for (int k = 0; k < 32; ++k) fprintf(stderr, " %08x", gw2_word(seq + (uint32_t)k * 4u));
        fprintf(stderr, "\n");
        return;
    }
    for (uint32_t i = 0u; i < arr_n && s_tr_walked < 200; ++i) {
        const uint32_t o = gw2_word(arr_d + i * 4u);
        if (!o || o < 0x04000000u || o >= 0x1a000000u) continue;
        if (tr_visited(o)) continue;
        s_tr_walked++;
        char cn[64]; cn[0] = '\0';
        const uint32_t cp = gw2_word(o + 0x20u);
        if (cp && mp_ok(cp + 0x18u, 4u)) ac_name(cp, cn, sizeof(cn));
        const uint32_t ld = gw2_word(o + 0x40u), ln = gw2_word(o + 0x4cu), lx = gw2_word(o + 0x50u);
        if (!cn[0]) { s_tr_unverified++; continue; }
        s_tr_verified++;
        if (ln > 0u) s_tr_with++; else s_tr_without++;
        fprintf(stderr, "[tr#] obj=0x%08x cls=\"%s\" parent=0x%08x links=(0x%08x,%u,%u)\n", o, cn, seq, ld, ln, lx);
        if (strcmp(cn, "Sequence") == 0) tr_walk(o, depth + 1);
    }
}

static void tr_probe(void) {
    const uint32_t gw = gw2_word(0x01c55b2cu);
    uint32_t pl = 0u;
    if (gw && mp_ok(gw + 0x3cu, 4u)) pl = gw2_word(gw + 0x3cu);
    if (!pl || !mp_ok(pl + 0x98u, 4u)) { fprintf(stderr, "[tr#] no level\n"); fflush(stderr); return; }
    const uint32_t gd = gw2_word(pl + 0x8cu), gn = gw2_word(pl + 0x90u);
    fprintf(stderr, "[tr#] level=0x%08x GameSequences Data=0x%08x Num=%u\n", pl, gd, gn);
    for (uint32_t i = 0u; i < gn && i < 8u; ++i) {
        const uint32_t sq = gw2_word(gd + i * 4u);
        if (!sq || sq < 0x04000000u || sq >= 0x1a000000u) continue;
        if (tr_visited(sq)) continue;
        char cn[64]; cn[0] = '\0';
        const uint32_t cp = mp_ok(sq + 0x24u, 4u) ? gw2_word(sq + 0x20u) : 0u;
        if (cp && mp_ok(cp + 0x18u, 4u)) ac_name(cp, cn, sizeof(cn));
        char on[64]; on[0] = '\0'; fo_name(sq, on, sizeof(on));
        fprintf(stderr, "[tr#] root sq=0x%08x cls=\"%s\" name=\"%s\"\n", sq, cn, on);
        tr_walk(sq, 1);
    }
    fprintf(stderr, "[tr#] walked=%d verified=%d unverified=%d with_links=%d without=%d\n",
            s_tr_walked, s_tr_verified, s_tr_unverified, s_tr_with, s_tr_without);
    fflush(stderr);
}

/* [sq2#] the four code-justified array/count pairs on the live Main_Sequence and Menu. */
static int s_sq2_done = 0;

static void sq2_line(const char* want) {
    for (uint32_t a = 0x04000000u; a + 0xe4u < 0x1a000000u; a += 4u) {
        if (!mp_ok(a + 0xe4u, 4u)) continue;
        if (gw2_word(a) != 0x01b34858u) continue;              /* Sequence vtable */
        const uint32_t cp = mp_ok(a + 0x24u, 4u) ? gw2_word(a + 0x20u) : 0u;
        if (!cp || !mp_ok(cp + 0x18u, 4u)) continue;
        char cn[64]; cn[0] = '\0';
        ac_name(cp, cn, sizeof(cn));
        if (strcmp(cn, "Sequence") != 0) continue;
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        if (strncmp(on, "Default__", 9) == 0) continue;
        if (strcmp(on, want) != 0) continue;
        fprintf(stderr, "[sq2#] name=\"%s\" obj=0x%08x m84=(0x%08x,%u,%u) m88_n=%u m6c=(0x%08x,%u,%u) m34=(0x%08x,%u,%u) mdc=(0x%08x,%u,%u)\n",
                on, a,
                gw2_word(a + 0x84u), gw2_word(a + 0x88u), gw2_word(a + 0x8cu), gw2_word(a + 0x88u),
                gw2_word(a + 0x6cu), gw2_word(a + 0x70u), gw2_word(a + 0x74u),
                gw2_word(a + 0x34u), gw2_word(a + 0x38u), gw2_word(a + 0x3cu),
                gw2_word(a + 0xdcu), gw2_word(a + 0xe0u), gw2_word(a + 0xe4u));
        const uint32_t n = gw2_word(a + 0x88u), d = gw2_word(a + 0x84u);
        if (n > 0u && d >= 0x04000000u && d < 0x1a000000u && mp_ok(d, 12u)) {
            for (int k = 0; k < 3 && (uint32_t)k < n; ++k) {
                const uint32_t c = gw2_word(d + (uint32_t)k * 4u);
                char cc[64]; cc[0] = '\0';
                if (c && mp_ok(c + 0x24u, 4u)) {
                    const uint32_t ccp = gw2_word(c + 0x20u);
                    if (ccp && mp_ok(ccp + 0x18u, 4u)) ac_name(ccp, cc, sizeof(cc));
                }
                fprintf(stderr, "[sq2#]   child[%d]=0x%08x cls=\"%s\"\n", k, c, cc);
            }
        }
        fflush(stderr);
    }
}

static void sq2_probe(void) { sq2_line("Main_Sequence"); sq2_line("Menu"); }

/* [pz#] which guard closes on USequence::UpdateOp after tick 1? Read-only, ticks 1..10. */
static void pz_line(int t) {
    const uint32_t gw = gw2_word(0x01c55b2cu);
    if (!gw || !mp_ok(gw + 0x70u, 4u)) return;
    const uint32_t a = gw2_word(gw + 0x68u);
    const uint32_t b = (a && mp_ok(a + 0x40u, 4u)) ? gw2_word(a + 0x3cu) : 0u;
    const uint32_t w50 = (b && mp_ok(b + 0x54u, 4u)) ? gw2_word(b + 0x50u) : 0u;
    const uint32_t pl = gw2_word(gw + 0x3cu);
    const uint32_t gn = (pl && mp_ok(pl + 0x94u, 4u)) ? gw2_word(pl + 0x90u) : 0u;
    fprintf(stderr, "[pz#] tick=%d world=0x%08x w68=0x%08x w68_3c=0x%08x w50=%u a4=%u perslevel=0x%08x gseq_num=%u\n",
            t, gw, a, b, w50, (unsigned)g_bs_p1_a4_hits, pl, gn);
    fflush(stderr);
}

/* [t3#] three DISAMBIGUATED counters per tick + direct IsPaused(World) measurement. */
volatile unsigned g_t3_uw = 0u;      /* UWorld::Tick entries (0x00b42956) */
volatile unsigned g_t3_isl = 0u;     /* IsPaused() calls (0x00b426de) */

static void t3_line(int t) {
    const uint32_t gw = gw2_word(0x01c55b2cu);
    fprintf(stderr, "[t3#] tick=%d our=%llu uw=%u swaps=%u a4=%u ispaused=%u world=0x%08x\n",
            t, (unsigned long long)g_bs_tick_count, (unsigned)g_t3_uw,
            (unsigned)g_bs_swap_count, (unsigned)g_bs_p1_a4_hits,
            (unsigned)g_t3_isl, gw);
    fflush(stderr);
}

/* [ip#] capture IsPaused(0x00b426de) RETURN values without calling it ourselves. */
volatile uint32_t g_ip_ret = 0u;
volatile int g_ip_armed = 0;
static int s_ip_last_tick = -1;
static uint32_t s_ip_v = 0u;

/* [gc#] every operand of the UWorld::Tick sequence-guard, ticks 1..3. */
static int s_gc_last = -1;

static void gc_line(int t) {
    const uint32_t gw = gw2_word(0x01c55b2cu);
    uint32_t w68 = 0u, w3c = 0u, w50 = 0u, p81 = 0u, pl = 0u, gn = 0u, gd = 0u;
    if (gw && mp_ok(gw + 0x20cu, 4u)) {
        w68 = gw2_word(gw + 0x68u);
        if (w68 && mp_ok(w68 + 0x40u, 4u)) {
            w3c = gw2_word(w68 + 0x3cu);
            if (w3c && mp_ok(w3c + 0x54u, 4u)) w50 = gw2_word(w3c + 0x50u);
        }
        if (mp_ok(gw + 0x208u, 4u)) p81 = gw2_word(gw + 0x204u);   /* piVar2[0x81] */
        if (mp_ok(gw + 0x48u, 4u)) pl = gw2_word(gw + 0x44u);      /* param_1+0x44 level */
        if (pl && mp_ok(pl + 0x94u, 4u)) { gn = gw2_word(pl + 0x90u); gd = gw2_word(pl + 0x8cu); }
    }
    fprintf(stderr, "[gc#] tick=%d world=0x%08x w68=0x%08x w3c=0x%08x w50=%u w204=0x%08x p81_80=%u level=0x%08x gseq=(0x%08x,%u) ip=%u a4=%u\n",
            t, gw, w68, w3c, w50, p81, (p81 >> 7) & 1u, pl, gd, gn,
            (unsigned)g_t3_isl, (unsigned)g_bs_p1_a4_hits);
    fflush(stderr);
}

/* [f3a#] the loop-body guard byte on Main_Sequence/Menu, ticks 1..5. */
static int s_f3a_last = -1;

static void f3a_one(int t, const char* want) {
    for (uint32_t a = 0x04000000u; a + 0xf0u < 0x1a000000u; a += 4u) {
        if (!mp_ok(a + 0xf0u, 4u)) continue;
        if (gw2_word(a) != 0x01b34858u) continue;
        const uint32_t cp = gw2_word(a + 0x20u);
        if (!cp || !mp_ok(cp + 0x18u, 4u)) continue;
        char cn[64]; cn[0] = '\0';
        ac_name(cp, cn, sizeof(cn));
        if (strcmp(cn, "Sequence") != 0) continue;
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        if (strncmp(on, "Default__", 9) == 0) continue;
        if (strcmp(on, want) != 0) continue;
        const uint32_t b3a = MEM8(a + 0x3au);
        fprintf(stderr, "[f3a#] tick=%d name=\"%s\" ptr=0x%08x b3a=0x%02x bit1=%u e8=0x%08x\n",
                t, on, a, b3a, (b3a >> 1) & 1u, gw2_word(a + 0xe8u));
        return;   /* first non-CDO match */
    }
    fprintf(stderr, "[f3a#] tick=%d name=\"%s\" NOT FOUND\n", t, want);
}

static void f3a_line(int t) { f3a_one(t, "Main_Sequence"); f3a_one(t, "Menu"); fflush(stderr); }

/* [cc#] census the callers of 0x00c25642 - whoever actually drives it. */
static int s_cc_n = 0;
static uint32_t s_cc_rets[16]; static int s_cc_nret = 0;

static void cc_entry(X86Cpu* cpu) {
    if (!s_cc_en || s_cc_n >= 20) return;
    if (!mp_ok(cpu->esp, 12u)) return;
    const uint32_t ret = MEM32(cpu->esp);
    const uint32_t ths = MEM32(cpu->esp + 4u);
    const uint32_t fb  = MEM32(cpu->esp + 8u);
    char cn[64]; cn[0] = '\0';
    uint32_t cp = 0u;
    if (ths && ths < 0x1a000000u && mp_ok(ths + 0x24u, 4u)) {
        cp = gw2_word(ths + 0x20u);
        if (cp && mp_ok(cp + 0x18u, 4u)) ac_name(cp, cn, sizeof(cn));
    }
    s_cc_n++;
    int seen = 0;
    for (int i = 0; i < s_cc_nret; ++i) if (s_cc_rets[i] == ret) { seen = 1; break; }
    if (!seen && s_cc_nret < 16) s_cc_rets[s_cc_nret++] = ret;
    fprintf(stderr, "[cc#] n=%d tick=%llu ret=0x%08x this=0x%08x cls=\"%s\" fb=0x%08x new=%d\n",
            s_cc_n, (unsigned long long)g_bs_tick_count, ret, ths, cn, fb, seen ? 0 : 1);
    fflush(stderr);
}

/* [dv#] driven-vs-frontend differential on the collector's tested fields. */
static int s_dv_n = 0;
static uint32_t s_dv_pts[20]; static int s_dv_np = 0;

static void dv_describe(const char* tag, uint32_t a) {
    char cn[64]; cn[0] = '\0';
    const uint32_t cp = mp_ok(a + 0x24u, 4u) ? gw2_word(a + 0x20u) : 0u;
    if (cp && mp_ok(cp + 0x18u, 4u)) ac_name(cp, cn, sizeof(cn));
    char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
    /* count children that cast to SeqEvent_SequenceActivated */
    int nev = 0;
    const uint32_t ed = gw2_word(a + 0x6cu), en = gw2_word(a + 0x70u);
    if (en && ed >= 0x04000000u && ed < 0x1a000000u && en < 4096u && mp_ok(ed, (en < 64u ? en : 64u) * 4u)) {
        for (uint32_t i = 0u; i < en && i < 64u; ++i) {
            const uint32_t c = gw2_word(ed + i * 4u);
            if (!c || c < 0x04000000u || c >= 0x1a000000u) continue;
            const uint32_t ccp = mp_ok(c + 0x24u, 4u) ? gw2_word(c + 0x20u) : 0u;
            if (!ccp || !mp_ok(ccp + 0x18u, 4u)) continue;
            char ccn[64]; ccn[0] = '\0';
            ac_name(ccp, ccn, sizeof(ccn));
            if (strcmp(ccn, "SeqEvent_SequenceActivated") == 0) nev++;
        }
    }
    fprintf(stderr, "[dv#] %s ptr=0x%08x name=\"%s\" cls=\"%s\" m34=(0x%08x,%u) m6c=(0x%08x,%u) b3a=0x%02x e8=0x%08x nseqev=%d\n",
            tag, a, on, cn, gw2_word(a + 0x34u), gw2_word(a + 0x38u),
            ed, en, MEM8(a + 0x3au), gw2_word(a + 0xe8u), nev);
    fflush(stderr);
}

static void dv_entry(X86Cpu* cpu) {
    if (!s_dv_en || s_dv_n >= 20) return;
    if (!mp_ok(cpu->esp + 8u, 4u)) return;
    const uint32_t ths = MEM32(cpu->esp + 4u);
    if (!ths || ths < 0x04000000u || ths >= 0x1a000000u) return;
    for (int i = 0; i < s_dv_np; ++i) if (s_dv_pts[i] == ths) return;
    if (s_dv_np < 20) s_dv_pts[s_dv_np++] = ths;
    s_dv_n++;
    dv_describe("driven", ths);
}

static void dv_frontend(void) {
    const char* want[2] = {"Main_Sequence", "Menu"};
    for (int w = 0; w < 2; ++w) {
        for (uint32_t a = 0x04000000u; a + 0xf0u < 0x1a000000u; a += 4u) {
            if (!mp_ok(a + 0xf0u, 4u)) continue;
            if (gw2_word(a) != 0x01b34858u) continue;
            char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
            if (strncmp(on, "Default__", 9) == 0) continue;
            if (strcmp(on, want[w]) != 0) continue;
            dv_describe("FRONTEND", a);
            break;
        }
    }
}

/* [ch2#] Menu's SeqEvent children and their +0xdc/+0xe0 activation-link arrays. */
static int s_ch2_done = 0;

static void ch2_run(void) {
    uint32_t menu = 0u;
    for (uint32_t a = 0x04000000u; a + 0xf0u < 0x1a000000u; a += 4u) {
        if (!mp_ok(a + 0xf0u, 4u)) continue;
        if (gw2_word(a) != 0x01b34858u) continue;
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        if (strncmp(on, "Default__", 9) == 0) continue;
        if (strcmp(on, "Menu") == 0) { menu = a; break; }
    }
    fprintf(stderr, "[ch2#] menu=0x%08x\n", menu);
    if (!menu) { fflush(stderr); return; }
    const uint32_t ed = gw2_word(menu + 0x6cu), en = gw2_word(menu + 0x70u);
    fprintf(stderr, "[ch2#] menu events=(0x%08x,%u)\n", ed, en);
    int nev = 0, nz = 0;
    for (uint32_t i = 0u; i < en && i < 128u && mp_ok(ed + i * 4u, 4u); ++i) {
        const uint32_t c = gw2_word(ed + i * 4u);
        if (!c || c < 0x04000000u || c >= 0x1a000000u) continue;
        const uint32_t ccp = mp_ok(c + 0x24u, 4u) ? gw2_word(c + 0x20u) : 0u;
        if (!ccp || !mp_ok(ccp + 0x18u, 4u)) continue;
        char ccn[64]; ccn[0] = '\0';
        ac_name(ccp, ccn, sizeof(ccn));
        if (strcmp(ccn, "SeqEvent_SequenceActivated") != 0) continue;
        nev++;
        char en2[64]; en2[0] = '\0'; fo_name(c, en2, sizeof(en2));
        const uint32_t ld = gw2_word(c + 0xdcu), ln = gw2_word(c + 0xe0u);
        if (ln > 0u) nz++;
        fprintf(stderr, "[ch2#] ev=0x%08x name=\"%s\" out=(0x%08x,%u)\n", c, en2, ld, ln);
        if (ln > 0u && ld >= 0x04000000u && ld < 0x1a000000u && mp_ok(ld, 20u)) {
            fprintf(stderr, "[ch2#]   elem0: %08x %08x %08x %08x %08x\n",
                    gw2_word(ld), gw2_word(ld+4u), gw2_word(ld+8u), gw2_word(ld+12u), gw2_word(ld+16u));
        }
    }
    fprintf(stderr, "[ch2#] menu_seqevents=%d with_links=%d without=%d\n", nev, nz, nev - nz);
    /* find the PlayScreenFlow action node in Menu's object array */
    const uint32_t od = gw2_word(menu + 0x84u), on2 = gw2_word(menu + 0x88u);
    int found = 0;
    for (uint32_t i = 0u; i < on2 && i < 512u && od && mp_ok(od + i * 4u, 4u); ++i) {
        const uint32_t c = gw2_word(od + i * 4u);
        if (!c || c < 0x04000000u || c >= 0x1a000000u) continue;
        char ccn[64]; ccn[0] = '\0';
        const uint32_t ccp = mp_ok(c + 0x24u, 4u) ? gw2_word(c + 0x20u) : 0u;
        if (ccp && mp_ok(ccp + 0x18u, 4u)) ac_name(ccp, ccn, sizeof(ccn));
        if (strcmp(ccn, "XSeqAct_PlayScreenFlow") != 0) continue;
        found = 1;
        char cn3[64]; cn3[0] = '\0'; fo_name(c, cn3, sizeof(cn3));
        fprintf(stderr, "[ch2#] ACTION act=0x%08x name=\"%s\" out=(0x%08x,%u) flow94=0x%08x\n",
                c, cn3, gw2_word(c + 0xdcu), gw2_word(c + 0xe0u), gw2_word(c + 0x94u));
    }
    if (!found) fprintf(stderr, "[ch2#] ACTION not found in Menu's object array\n");
    fflush(stderr);
}

/* [ol#] output links at +0x4c (stride 0x30), verified vtables, full 307-entry scan. */
static int s_ol_done = 0;

static int ol_is_opvt(uint32_t vt) {
    /* USequenceOp-family vtables are __DATA pointers in the known range. */
    return (vt >= 0x01a3b000u && vt <= 0x01cfb000u);
}

static void ol_one(const char* tag, uint32_t c) {
    const uint32_t vt = gw2_word(c);
    if (!ol_is_opvt(vt)) {
        fprintf(stderr, "[ol#] %s ev=0x%08x SKIP vtable=0x%08x\n", tag, c, vt);
        return;
    }
    char cn[64]; cn[0] = '\0'; fo_name(c, cn, sizeof(cn));
    const uint32_t d = gw2_word(c + 0x4cu), n = gw2_word(c + 0x50u), x = gw2_word(c + 0x54u);
    fprintf(stderr, "[ol#] %s ev=0x%08x name=\"%s\" vt=0x%08x out=(Data=0x%08x, Num=%u, Max=%u)\n",
            tag, c, cn, vt, d, n, x);
    if (n > 0u && d >= 0x04000000u && d < 0x1a000000u && mp_ok(d, 16u)) {
        fprintf(stderr, "[ol#]   elem0: %08x %08x %08x %08x\n",
                gw2_word(d), gw2_word(d+4u), gw2_word(d+8u), gw2_word(d+12u));
    }
}

static void ol_run(void) {
    uint32_t menu = 0u, cdo = 0u;
    for (uint32_t a = 0x04000000u; a + 0x100u < 0x1a000000u; a += 4u) {
        if (!mp_ok(a + 0xfcu, 4u)) continue;
        if (gw2_word(a) != 0x01b34858u) continue;
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        if (strncmp(on, "Default__", 9) == 0) { if (!cdo) cdo = a; continue; }
        if (strcmp(on, "Menu") == 0 && !menu) menu = a;
    }
    fprintf(stderr, "[ol#] menu=0x%08x cdo=0x%08x\n", menu, cdo);
    if (!menu) { fflush(stderr); return; }
    const uint32_t ed = gw2_word(menu + 0x6cu), en = gw2_word(menu + 0x70u);
    fprintf(stderr, "[ol#] menu events array Num=%u\n", en);
    int examined = 0, match = 0, dat0 = 0, alloc0 = 0, npos = 0;
    for (uint32_t i = 0u; i < en && i < 4096u; ++i) {
        if (!mp_ok(ed + i * 4u, 4u)) break;
        const uint32_t c = gw2_word(ed + i * 4u);
        if (!c || c < 0x04000000u || c >= 0x1a000000u) continue;
        examined++;
        const uint32_t ccp = mp_ok(c + 0x24u, 4u) ? gw2_word(c + 0x20u) : 0u;
        if (!ccp || !mp_ok(ccp + 0x18u, 4u)) continue;
        char ccn[64]; ccn[0] = '\0';
        ac_name(ccp, ccn, sizeof(ccn));
        if (strcmp(ccn, "SeqEvent_SequenceActivated") != 0) continue;
        match++;
        const uint32_t d = gw2_word(c + 0x4cu), n = gw2_word(c + 0x50u);
        if (d == 0u) dat0++; else if (n == 0u) alloc0++; else npos++;
        if (match <= 8) ol_one("ev", c);
    }
    fprintf(stderr, "[ol#] EXAMINED=%d MATCHED=%d| Data==0:%d  Data!=0&&Num==0:%d  Num>0:%d\n",
            examined, match, dat0, alloc0, npos);
    if (cdo) {
        const uint32_t ed2 = gw2_word(cdo + 0x6cu), en2 = gw2_word(cdo + 0x70u);
        fprintf(stderr, "[ol#] CDO events array Num=%u\n", en2);
        for (uint32_t i = 0u; i < en2 && i < 4096u; ++i) {
            if (!mp_ok(ed2 + i * 4u, 4u)) break;
            const uint32_t c = gw2_word(ed2 + i * 4u);
            if (!c || c < 0x04000000u || c >= 0x1a000000u) continue;
            const uint32_t ccp = mp_ok(c + 0x24u, 4u) ? gw2_word(c + 0x20u) : 0u;
            if (!ccp || !mp_ok(ccp + 0x18u, 4u)) continue;
            char ccn[64]; ccn[0] = '\0';
            ac_name(ccp, ccn, sizeof(ccn));
            if (strcmp(ccn, "SeqEvent_SequenceActivated") != 0) continue;
            ol_one("CDO", c);
            break;
        }
    }
    fflush(stderr);
}

/* [op#] census: does ANY live USequenceOp (or CDO) have Num>0 at +0x4c? */
static int s_op_done = 0;

static void op_census(void) {
    unsigned live = 0u, skipped = 0u, cdon = 0u;
    unsigned l_d0 = 0u, l_n0 = 0u, l_pos = 0u;
    unsigned c_d0 = 0u, c_n0 = 0u, c_pos = 0u;
    int shown_l = 0, shown_c = 0;
    for (uint32_t a = 0x04000000u; a + 0x6cu < 0x1a000000u; a += 4u) {
        if (!mp_ok(a + 0x58u, 4u)) continue;
        const uint32_t vt = gw2_word(a);
        if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;   /* vtable must be __DATA */
        const uint32_t cp = mp_ok(a + 0x24u, 4u) ? gw2_word(a + 0x20u) : 0u;
        if (!cp || cp < 0x04000000u || cp >= 0x1a000000u) continue;
        char cn[64]; cn[0] = '\0';
        ac_name(cp, cn, sizeof(cn));
        if (!cn[0]) continue;
        /* USequenceOp family: Sequence/SeqAct_/SeqEvent_/SeqCond_/SeqVar_ (superclass of all) */
        const int isop = (strcmp(cn, "Sequence") == 0 || strncmp(cn, "SeqAct_", 7) == 0 ||
                          strncmp(cn, "SeqEvent_", 9) == 0 || strncmp(cn, "SeqCond_", 8) == 0 ||
                          strncmp(cn, "SeqVar_", 7) == 0 || strncmp(cn, "XSeqAct_", 8) == 0 ||
                          strncmp(cn, "XSeqEvent_", 10) == 0 || strncmp(cn, "XSeqVar_", 8) == 0);
        if (!isop) { skipped++; continue; }
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        const int isdef = (strncmp(on, "Default__", 9) == 0);
        const uint32_t d = gw2_word(a + 0x4cu), n = gw2_word(a + 0x50u), x = gw2_word(a + 0x54u);
        if (isdef) {
            cdon++;
            if (d == 0u) c_d0++; else if (n == 0u) c_n0++; else c_pos++;
            if (shown_c < 8) { shown_c++;
                fprintf(stderr, "[op#] CDO 0x%08x cls=\"%s\" out=(0x%08x,%u,%u)\n", a, cn, d, n, x); }
            continue;
        }
        live++;
        if (d == 0u) l_d0++; else if (n == 0u) l_n0++; else l_pos++;
        if (shown_l < 8) { shown_l++;
            fprintf(stderr, "[op#] LIVE 0x%08x cls=\"%s\" out=(0x%08x,%u,%u)\n", a, cn, d, n, x); }
    }
    fprintf(stderr, "[op#] LIVE=%u SKIPPED=%u CDO=%u\n", live, skipped, cdon);
    fprintf(stderr, "[op#] live buckets: Data==0:%u  Data!=0&&Num==0:%u  Num>0:%u\n", l_d0, l_n0, l_pos);
    fprintf(stderr, "[op#] cdo  buckets: Data==0:%u  Data!=0&&Num==0:%u  Num>0:%u\n", c_d0, c_n0, c_pos);
    fflush(stderr);
}

/* [pc2#] per-class live-vs-CDO population at +0x4c. */
static int s_pc2_done = 0;
#define PC2_MAXC 4096
static char pc2_cls[PC2_MAXC][40];
static uint32_t pc2_live[PC2_MAXC], pc2_lp[PC2_MAXC], pc2_cdo[PC2_MAXC], pc2_cp[PC2_MAXC];
static int pc2_n = 0;

static int pc2_slot(const char* cn) {
    for (int i = 0; i < pc2_n; ++i) if (strncmp(pc2_cls[i], cn, 39) == 0) return i;
    if (pc2_n >= PC2_MAXC) return -1;
    strncpy(pc2_cls[pc2_n], cn, 39); pc2_cls[pc2_n][39] = '\0';
    return pc2_n++;
}

static void pc2_census(void) {
    uint32_t weird_cls = 0xffffffffu;
    for (uint32_t a = 0x04000000u; a + 0x6cu < 0x1a000000u; a += 4u) {
        if (!mp_ok(a + 0x58u, 4u)) continue;
        const uint32_t vt = gw2_word(a);
        if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;
        const uint32_t cp = mp_ok(a + 0x24u, 4u) ? gw2_word(a + 0x20u) : 0u;
        if (!cp || cp < 0x04000000u || cp >= 0x1a000000u) continue;
        char cn[64]; cn[0] = '\0';
        ac_name(cp, cn, sizeof(cn));
        if (!cn[0]) continue;
        const int isop = (strcmp(cn, "Sequence") == 0 || strncmp(cn, "SeqAct_", 7) == 0 ||
                          strncmp(cn, "SeqEvent_", 9) == 0 || strncmp(cn, "SeqCond_", 8) == 0 ||
                          strncmp(cn, "SeqVar_", 7) == 0 || strncmp(cn, "XSeqAct_", 8) == 0 ||
                          strncmp(cn, "XSeqEvent_", 10) == 0 || strncmp(cn, "XSeqVar_", 8) == 0);
        if (!isop) continue;
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        const int isdef = (strncmp(on, "Default__", 9) == 0);
        const uint32_t d = gw2_word(a + 0x4cu), n = gw2_word(a + 0x50u), x = gw2_word(a + 0x54u);
        if (!isdef && n > x) {    /* impossible triple */
            if (weird_cls == 0xffffffffu) weird_cls = (uint32_t)pc2_slot(cn);
            else weird_cls = 0xfffffffeu;
        }
        const int s = pc2_slot(cn);
        if (s < 0) continue;
        if (isdef) { pc2_cdo[s]++; if (n > 0u) pc2_cp[s]++; }
        else       { pc2_live[s]++; if (n > 0u) pc2_lp[s]++; }
    }
    int total_live = 0, total_cdo = 0;
    for (int i = 0; i < pc2_n; ++i) { total_live += (int)pc2_live[i]; total_cdo += (int)pc2_cdo[i]; }
    fprintf(stderr, "[pc2#] classes=%d total_live=%d total_cdo=%d\n", pc2_n, total_live, total_cdo);
    /* every Seq class, plus top live */
    int shown = 0;
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < pc2_n; ++i) {
            if (pc2_live[i] == 0u && pc2_cdo[i] == 0u) continue;
            const int isseq = (strstr(pc2_cls[i], "Seq") != 0);
            if (pass == 0 && !isseq) continue;
            if (pass == 1 && isseq) continue;
            if (pass == 1 && shown >= 20) continue;
            if (pass == 1) shown++;
            fprintf(stderr, "[pc2#] cls=\"%s\" live=%u live_num=%u cdo=%u cdo_num=%u\n",
                    pc2_cls[i], pc2_live[i], pc2_lp[i], pc2_cdo[i], pc2_cp[i]);
        }
    }
    if (weird_cls == 0xfffffffeu) fprintf(stderr, "[pc2#] IMPOSSIBLE-NUM class: MULTIPLE\n");
    else if (weird_cls != 0xffffffffu) fprintf(stderr, "[pc2#] IMPOSSIBLE-NUM class: \"%s\"\n", pc2_cls[weird_cls]);
    else fprintf(stderr, "[pc2#] IMPOSSIBLE-NUM class: none\n");
    fflush(stderr);
}

/* [pl#] walk UClass property chains for three event/act classes. */
static int s_pl_done = 0;

static void pl_one(const char* want) {
    for (uint32_t a = 0x04000000u; a + 0x60u < 0x1a000000u; a += 4u) {
        if (!mp_ok(a + 0x40u, 4u)) continue;
        const uint32_t vt = gw2_word(a);
        if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;
        char cn[64]; cn[0] = '\0'; fo_name(a, cn, sizeof(cn));
        if (strncmp(cn, "Default__", 9) != 0) continue;
        const uint32_t cp = mp_ok(a + 0x24u, 4u) ? gw2_word(a + 0x20u) : 0u;
        if (!cp || !mp_ok(cp + 0x18u, 4u)) continue;
        char ccn[64]; ccn[0] = '\0'; ac_name(cp, ccn, sizeof(ccn));
        if (strcmp(ccn, want) != 0) continue;
        const uint32_t a4 = mp_ok(cp + 0xa4u, 4u) ? gw2_word(cp + 0xa4u) : 0u;
        fprintf(stderr, "[pl#] cls=\"%s\" cdo=0x%08x class=0x%08x vta4=0x%08x\n", want, a, cp, a4);
        /* Proven offsets: chain head = [class+0x38]; sibling = [p+0x28]. */
        uint32_t p = mp_ok(cp + 0x38u, 4u) ? gw2_word(cp + 0x38u) : 0u;
        uint32_t seen[200]; int nseen = 0; int nprops = 0;
        while (p && nprops < 200) {
            if (p < 0x04000000u || p >= 0x1a000000u || !mp_ok(p + 0x48u, 4u)) {
                fprintf(stderr, "[pl2#]   p=0x%08x UNRESOLVED (bad ptr)\n", p);
                break;
            }
            int cyc = 0;
            for (int q = 0; q < nseen; ++q) { if (seen[q] == p) { cyc = 1; break; } }
            if (cyc) { fprintf(stderr, "[pl2#]   CYCLE at 0x%08x\n", p); break; }
            if (nseen < 200) seen[nseen++] = p;
            const uint32_t nn = gw2_word(p + 0x18u);
            char np[64]; np[0] = 0;
            if (nn && mp_ok(nn + 0x18u, 4u)) ac_name(nn, np, sizeof(np));
            const uint32_t o40 = gw2_word(p + 0x40u), o44 = gw2_word(p + 0x44u), fl = gw2_word(p + 0x34u);
            if (np[0])
                fprintf(stderr, "[pl2#] cls=\"%s\" p=0x%08x name=\"%s\" off40=0x%03x off44=0x%03x flags=0x%08x\n",
                        want, p, np, o40, o44, fl);
            else
                fprintf(stderr, "[pl2#] cls=\"%s\" p=0x%08x UNRESOLVED nn=0x%08x off40=0x%03x off44=0x%03x flags=0x%08x\n",
                        want, p, nn, o40, o44, fl);
            nprops++;
            p = gw2_word(p + 0x28u);
        }
        fprintf(stderr, "[pl2#] cls=\"%s\" props=%d\n", want, nprops);
        for (int i = 0; i < 64 && p; ++i) {
            if (p < 0x04000000u || p >= 0x1a000000u || !mp_ok(p + 0x38u, 4u)) {
                fprintf(stderr, "[pl#]   p=0x%08x UNRESOLVED (bad ptr)\n", p); break; }
            const uint32_t nn = gw2_word(p + 0x18u);
            char np[64]; np[0] = '\0';
            if (nn && mp_ok(nn + 0x18u, 4u)) ac_name(nn, np, sizeof(np));
            if (!np[0]) { fprintf(stderr, "[pl#]   p=0x%08x UNRESOLVED name=0x%08x\n", p, nn); break; }
            const uint32_t off = gw2_word(p + 0x30u), fl = gw2_word(p + 0x34u);
            fprintf(stderr, "[pl#]   p=0x%08x name=\"%s\" off=0x%03x flags=0x%08x\n", p, np, off, fl);
            p = 0u;   /* linked-list next unknown; single-hop per candidate is enough */
        }
        fflush(stderr);
        return;
    }
    fprintf(stderr, "[pl#] cls=\"%s\" NOT FOUND\n", want);
}

static void pl_run(void) {
    pl_one("SeqEvent_SequenceActivated");
    pl_one("SeqAct_WaitForLevelsVisible");
    pl_one("SeqEvent_LevelLoaded");
    fflush(stderr);
}

/* [cf#] DIAGNOSTIC ONLY (BS_CDOFIX): give +0x4c-empty instances their CDO's links. */
static int s_cf_done = 0, s_cf_copies = 0;

static void cf_fix(void) {
    for (uint32_t a = 0x04000000u; a + 0x6cu < 0x1a000000u && s_cf_copies < 200; a += 4u) {
        if (!mp_ok(a + 0x58u, 4u)) continue;
        const uint32_t vt = gw2_word(a);
        if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;
        const uint32_t cp = mp_ok(a + 0x24u, 4u) ? gw2_word(a + 0x20u) : 0u;
        if (!cp || cp < 0x04000000u || cp >= 0x1a000000u) continue;
        char cn[64]; cn[0] = '\0';
        ac_name(cp, cn, sizeof(cn));
        if (!cn[0]) continue;
        const int isev = (strncmp(cn, "SeqEvent_", 9) == 0 || strncmp(cn, "XSeqEvent_", 10) == 0);
        if (!isev) continue;
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        if (strncmp(on, "Default__", 9) == 0) continue;
        if (gw2_word(a + 0x4cu) != 0u) continue;   /* only never-allocated */
        /* find the CDO of this class */
        uint32_t cdo = 0u;
        for (uint32_t b = 0x04000000u; b + 0x6cu < 0x1a000000u; b += 4u) {
            if (!mp_ok(b + 0x24u, 4u)) continue;
            const uint32_t bcp = gw2_word(b + 0x20u);
            if (bcp != cp) continue;
            char bn[64]; bn[0] = '\0'; fo_name(b, bn, sizeof(bn));
            if (strncmp(bn, "Default__", 9) == 0) { cdo = b; break; }
        }
        if (!cdo) continue;
        const uint32_t d = gw2_word(cdo + 0x4cu), n = gw2_word(cdo + 0x50u), x = gw2_word(cdo + 0x54u);
        if (n == 0u || d == 0u) continue;
        MEM32(a + 0x4cu) = d; MEM32(a + 0x50u) = n; MEM32(a + 0x54u) = x;
        s_cf_copies++;
        if (s_cf_copies <= 20)
            fprintf(stderr, "[cf#] obj=0x%08x cls=\"%s\" copied Num=%u elem=0x30\n", a, cn, n);
    }
    fprintf(stderr, "[cf#] copies=%d\n", s_cf_copies);
    fflush(stderr);
}

/* [av#] do CheckActivate / Activate / the collector ever run? */
volatile unsigned g_av_chk = 0u, g_av_act = 0u, g_av_col = 0u, g_av_tc = 0u;
volatile unsigned long long g_av_chk_t = 0ull;

static void av_report(void) {
    fprintf(stderr, "[av#] fn=0x00c26394(CheckActivate) hits=%u first_tick=%llu\n", g_av_chk, g_av_chk_t);
    fprintf(stderr, "[av#] fn=0x00c26008(EventActivate) hits=%u\n", g_av_act);
    fprintf(stderr, "[av#] fn=0x00c25722(collector) hits=%u\n", g_av_col);
    fprintf(stderr, "[av#] fn=0x00c26722(TriggerCount++) hits=%u\n", g_av_tc);
    fflush(stderr);
}

/* [gd#] the two child-update guards: [seq+0x88] and the IsSequenceEnabled helper. */
static int s_gd_last = -1;

static int gd_enabled(uint32_t seq, int depth) {
    if (depth > 8 || !seq || !mp_ok(seq + 0xecu, 4u)) return 0;
    if ((MEM8(seq + 0xe8u) & 1u) == 0u) return 0;
    const uint32_t par = gw2_word(seq + 0x2cu);
    if (!par) return 1;
    return gd_enabled(par, depth + 1);
}

static void gd_one(int t, const char* want) {
    for (uint32_t a = 0x04000000u; a + 0xf0u < 0x1a000000u; a += 4u) {
        if (!mp_ok(a + 0xf0u, 4u)) continue;
        if (gw2_word(a) != 0x01b34858u) continue;
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        if (strncmp(on, "Default__", 9) == 0) continue;
        if (strcmp(on, want) != 0) continue;
        const uint32_t n88 = gw2_word(a + 0x88u);
        const uint32_t par = gw2_word(a + 0x2cu);
        const uint32_t e8 = gw2_word(a + 0xe8u);
        const int en = gd_enabled(a, 0);
        fprintf(stderr, "[gd#] tick=%d name=\"%s\" ptr=0x%08x n88=%u helper=%d e8=0x%08x parent=0x%08x\n",
                t, on, a, n88, en, e8, par);
        fflush(stderr);
        return;
    }
    fprintf(stderr, "[gd#] tick=%d name=\"%s\" NOT FOUND\n", t, want);
}

static void gd_line(int t) { gd_one(t, "Main_Sequence"); gd_one(t, "Menu"); }

/* [e5#] what are the objects in [seq+0x84]? vtable-gated to USequence. */
static int s_e5_last = -1;

static void e5_one(int t, const char* want) {
    for (uint32_t a = 0x04000000u; a + 0xf0u < 0x1a000000u; a += 4u) {
        if (!mp_ok(a + 0xf0u, 4u)) continue;
        if (gw2_word(a) != 0x01b34858u) continue;   /* USequence gate */
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        if (strncmp(on, "Default__", 9) == 0) continue;
        if (strcmp(on, want) != 0) continue;
        const uint32_t d = gw2_word(a + 0x84u), n = gw2_word(a + 0x88u), x = gw2_word(a + 0x8cu);
        fprintf(stderr, "[e5#] tick=%d seq=\"%s\" ptr=0x%08x m84=(0x%08x,%u,%u)\n", t, on, a, d, n, x);
        for (uint32_t i = 0u; i < n && i < 8u; ++i) {
            if (!mp_ok(d + i * 4u, 4u)) break;
            const uint32_t p = gw2_word(d + i * 4u);
            if (!p || p < 0x04000000u || p >= 0x1a000000u || !mp_ok(p + 0x24u, 4u)) {
                fprintf(stderr, "[e5#]   seq=\"%s\" i=%u raw=0x%08x NOT-OBJECT\n", on, i, p);
                continue;
            }
            const uint32_t cp = gw2_word(p + 0x20u);
            char cn[64]; cn[0] = '\0';
            if (cp && mp_ok(cp + 0x18u, 4u)) ac_name(cp, cn, sizeof(cn));
            char pn[64]; pn[0] = '\0'; fo_name(p, pn, sizeof(pn));
            fprintf(stderr, "[e5#]   seq=\"%s\" i=%u p=0x%08x cls=\"%s\" name=\"%s\"\n", on, i, p, cn, pn);
        }
        /* also: first 3 of +0x6c for Menu */
        if (strcmp(want, "Menu") == 0) {
            const uint32_t od = gw2_word(a + 0x6cu), onn = gw2_word(a + 0x70u);
            for (uint32_t i = 0u; i < onn && i < 3u; ++i) {
                const uint32_t p = gw2_word(od + i * 4u);
                if (!p || p < 0x04000000u || p >= 0x1a000000u) continue;
                const uint32_t cp = mp_ok(p + 0x24u, 4u) ? gw2_word(p + 0x20u) : 0u;
                char cn[64]; cn[0] = '\0';
                if (cp && mp_ok(cp + 0x18u, 4u)) ac_name(cp, cn, sizeof(cn));
                fprintf(stderr, "[e5#]   MENU-m6c i=%u p=0x%08x cls=\"%s\"\n", i, p, cn);
            }
        }
        fflush(stderr);
        return;
    }
    fprintf(stderr, "[e5#] tick=%d seq=\"%s\" NOT FOUND\n", t, want);
}

static void e5_line(int t) { e5_one(t, "Main_Sequence"); e5_one(t, "Menu"); }

/* [ac#] event activation slot 0x00c2618a: who receives it? */
volatile unsigned g_ac_hits = 0u;
volatile unsigned long long g_ac_first = 0ull;
static int s_ac_n = 0;
static uint32_t s_ac_menu_evs[64]; static int s_ac_nmev = 0;

static void ac_menu_events(void) {
    for (uint32_t a = 0x04000000u; a + 0xf0u < 0x1a000000u && s_ac_nmev < 64; a += 4u) {
        if (!mp_ok(a + 0xf0u, 4u)) continue;
        if (gw2_word(a) != 0x01b34858u) continue;
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        if (strcmp(on, "Menu") != 0) continue;
        const uint32_t ed = gw2_word(a + 0x6cu), en = gw2_word(a + 0x70u);
        for (uint32_t i = 0u; i < en && i < 4096u; ++i) {
            if (!mp_ok(ed + i * 4u, 4u)) break;
            const uint32_t c = gw2_word(ed + i * 4u);
            if (!c || c < 0x04000000u || c >= 0x1a000000u) continue;
            const uint32_t cp = mp_ok(c + 0x24u, 4u) ? gw2_word(c + 0x20u) : 0u;
            if (!cp || !mp_ok(cp + 0x18u, 4u)) continue;
            char ccn[64]; ccn[0] = '\0'; ac_name(cp, ccn, sizeof(ccn));
            if (strcmp(ccn, "SeqEvent_SequenceActivated") != 0) continue;
            if (s_ac_nmev < 64) s_ac_menu_evs[s_ac_nmev++] = c;
        }
        return;
    }
}

static void ac_entry(X86Cpu* cpu) {
    if (!s_ac_en) return;
    if (s_ac_n >= 20) return;
    if (!mp_ok(cpu->esp + 8u, 4u)) return;
    const uint32_t ths = MEM32(cpu->esp + 4u);
    s_ac_n++;
    int ismenu = 0;
    if (!s_ac_nmev) ac_menu_events();
    for (int i = 0; i < s_ac_nmev; ++i) if (s_ac_menu_evs[i] == ths) { ismenu = 1; break; }
    char cn[64]; cn[0] = '\0';
    const uint32_t cp = (ths && mp_ok(ths + 0x24u, 4u)) ? gw2_word(ths + 0x20u) : 0u;
    if (cp && mp_ok(cp + 0x18u, 4u)) ac_name(cp, cn, sizeof(cn));
    char on[64]; on[0] = '\0'; if (ths) fo_name(ths, on, sizeof(on));
    fprintf(stderr, "[ac#] n=%d tick=%llu this=0x%08x cls=\"%s\" name=\"%s\" menu_event=%d\n",
            s_ac_n, (unsigned long long)g_bs_tick_count, ths, cn, on, ismenu);
    fflush(stderr);
}

/* [sa#] USequence::Activate (0x00c24b0e): who receives it? */
volatile unsigned g_sa_hits = 0u;
volatile unsigned long long g_sa_first = 0ull;
static int s_sa_n = 0;
static uint32_t s_sa_menu = 0u; static int s_sa_menufound = 0;

static void sa_entry(X86Cpu* cpu) {
    if (!s_sa_en) return;
    if (!mp_ok(cpu->esp + 8u, 4u)) return;
    const uint32_t ths = MEM32(cpu->esp + 4u);
    if (!s_sa_menufound) {
        s_sa_menufound = 1;
        for (uint32_t a = 0x04000000u; a + 0xf0u < 0x1a000000u; a += 4u) {
            if (!mp_ok(a + 0xf0u, 4u)) continue;
            if (gw2_word(a) != 0x01b34858u) continue;
            char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
            if (strncmp(on, "Default__", 9) == 0) continue;
            if (strcmp(on, "Menu") == 0) { s_sa_menu = a; break; }
        }
        fprintf(stderr, "[sa#] Menu=0x%08x\n", s_sa_menu);
    }
    if (s_sa_n >= 20) return;
    s_sa_n++;
    char cn[64]; cn[0] = '\0';
    const uint32_t cp = (ths && mp_ok(ths + 0x24u, 4u)) ? gw2_word(ths + 0x20u) : 0u;
    if (cp && mp_ok(cp + 0x18u, 4u)) ac_name(cp, cn, sizeof(cn));
    char on2[64]; on2[0] = '\0'; if (ths) fo_name(ths, on2, sizeof(on2));
    fprintf(stderr, "[sa#] n=%d tick=%llu this=0x%08x cls=\"%s\" name=\"%s\" is_menu=%d\n",
            s_sa_n, (unsigned long long)g_bs_tick_count, ths, cn, on2,
            (s_sa_menu && ths == s_sa_menu) ? 1 : 0);
    fflush(stderr);
}

/* [re#] remote-event fire check: CheckActivate 0xc26394 with RemoteEvent this. */
volatile unsigned g_re_ev = 0u, g_re_op = 0u;
volatile unsigned long long g_re_first = 0ull;
static int s_re_n = 0;

static void re_note(X86Cpu* cpu, const char* tag) {
    if (!s_re_en || s_re_n >= 20) return;
    if (!mp_ok(cpu->esp + 8u, 4u)) return;
    const uint32_t ths = MEM32(cpu->esp + 4u);
    char cn[64]; cn[0] = '\0';
    const uint32_t cp = (ths && mp_ok(ths + 0x24u, 4u)) ? gw2_word(ths + 0x20u) : 0u;
    if (cp && mp_ok(cp + 0x18u, 4u)) ac_name(cp, cn, sizeof(cn));
    char on[64]; on[0] = '\0'; if (ths) fo_name(ths, on, sizeof(on));
    s_re_n++;
    fprintf(stderr, "[re#] %s tick=%llu this=0x%08x cls=\"%s\" name=\"%s\"\n",
            tag, (unsigned long long)g_bs_tick_count, ths, cn, on);
    fflush(stderr);
}

/* [sn#] the real remote-event sender path: XSeqAct_ActiveRemoteEvent::Activate. */
volatile unsigned g_sn_act = 0u, g_sn_tu = 0u;
volatile unsigned long long g_sn_first = 0ull;
static int s_sn_n = 0;

static void sn_note(X86Cpu* cpu, const char* tag) {
    if (!s_sn_en || s_sn_n >= 20) return;
    if (!mp_ok(cpu->esp + 8u, 4u)) return;
    const uint32_t ths = MEM32(cpu->esp + 4u);
    char cn[64]; cn[0] = '\0';
    const uint32_t cp = (ths && mp_ok(ths + 0x24u, 4u)) ? gw2_word(ths + 0x20u) : 0u;
    if (cp && mp_ok(cp + 0x18u, 4u)) ac_name(cp, cn, sizeof(cn));
    char on[64]; on[0] = '\0'; if (ths) fo_name(ths, on, sizeof(on));
    s_sn_n++;
    fprintf(stderr, "[sn#] %s tick=%llu this=0x%08x cls=\"%s\" name=\"%s\"\n",
            tag, (unsigned long long)g_bs_tick_count, ths, cn, on);
    fflush(stderr);
}

/* [rs#] EXPERIMENT (BS_RESEND): fire a live XSeqEvent_RemoteEvent via CheckActivate. */
volatile unsigned g_rs_menu_act = 0u, g_rs_flow = 0u, g_rs_pf = 0u, g_rs_oa = 0u, g_rs_lm = 0u;
static int s_rs_done = 0, s_rs_fired = 0;
static unsigned g_rs_act_before = 0u;

static void rs_run(X86Cpu* cpu) {
    int nrev = 0; uint32_t target = 0u;
    for (uint32_t a = 0x04000000u; a + 0xf0u < 0x1a000000u; a += 4u) {
        if (!mp_ok(a + 0x84u, 4u)) continue;
        const uint32_t vt = gw2_word(a);
        if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;
        const uint32_t cp = gw2_word(a + 0x20u);
        if (!cp || !mp_ok(cp + 0x18u, 4u)) continue;
        char cn[64]; cn[0] = '\0'; ac_name(cp, cn, sizeof(cn));
        if (strcmp(cn, "XSeqEvent_RemoteEvent") != 0 && strcmp(cn, "SeqEvent_RemoteEvent") != 0) continue;
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        const uint32_t ld = gw2_word(a + 0x4cu), ln = gw2_word(a + 0x50u);
        if (nrev < 20) fprintf(stderr, "[rs#] rev[%d] obj=0x%08x name=\"%s\" links=(0x%08x,%u)\n", nrev, a, on, ld, ln);
        nrev++;
        if (!target) target = a;
    }
    fprintf(stderr, "[rs#] live RemoteEvent objects=%d target=0x%08x\n", nrev, target);
    if (!target) { fflush(stderr); return; }
    const uint32_t a6[5] = { target, 1u, 0u, 0u, 0u };   /* this, a2=1, a3=0, a4=0, a5=0 */
    uint32_t eax = 0u;
    g_rs_act_before = g_sn_act;
    const int did = bs_guest_call(cpu, 0x00c26394u, a6, 5u, &eax);
    s_rs_fired = did ? 1 : 0;
    fprintf(stderr, "[rs#] SENT CheckActivate(this=0x%08x,1,0,0,0) did=%d eax=0x%08x\n", target, did, eax);
    fflush(stderr);
}

static void rs_report(void) {
    fprintf(stderr, "[rs#] RESULT fired=%d menu_act=%u flow011d180c=%u playflow=%u onactivate=%u loadmovie=%u (act_before=%u now=%u)\n",
            s_rs_fired, g_rs_menu_act, g_rs_flow, g_rs_pf, g_rs_oa, g_rs_lm, g_rs_act_before, g_sn_act);
    fflush(stderr);
}

/* [fx#] EXPERIMENT (BS_FIRE): give a LIVE XSeqEvent_RemoteEvent its CDO links, then fire it. */
static int s_fx_done = 0, s_fx_fired = 0; static unsigned g_fx_n = 0u;

static void fx_run(X86Cpu* cpu) {
    uint32_t cdo = 0u, live = 0u;
    for (uint32_t a = 0x04000000u; a + 0xf0u < 0x1a000000u; a += 4u) {
        if (!mp_ok(a + 0x84u, 4u)) continue;
        const uint32_t vt = gw2_word(a);
        if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;
        const uint32_t cp = gw2_word(a + 0x20u);
        if (!cp || !mp_ok(cp + 0x18u, 4u)) continue;
        char cn[64]; cn[0] = '\0'; ac_name(cp, cn, sizeof(cn));
        if (strcmp(cn, "XSeqEvent_RemoteEvent") != 0) continue;
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        const int isdef = (strncmp(on, "Default__", 9) == 0);
        if (isdef) { if (!cdo) cdo = a; continue; }
        if (g_fx_n < 8) {
            const uint32_t ld = gw2_word(a + 0x4cu), ln = gw2_word(a + 0x50u);
            fprintf(stderr, "[fx#] LIVE cand 0x%08x name=\"%s\" links=(0x%08x,%u)\n", a, on, ld, ln);
        }
        g_fx_n++;
        if (!live) live = a;
    }
    fprintf(stderr, "[fx#] live_count=%u cdo=0x%08x chosen=0x%08x\n", g_fx_n, cdo, live);
    if (!live || !cdo) { fprintf(stderr, "[fx#] ABORT: need both a live instance and a CDO\n"); fflush(stderr); return; }
    const uint32_t cd = gw2_word(cdo + 0x4cu), cn2 = gw2_word(cdo + 0x50u), cx = gw2_word(cdo + 0x54u);
    const uint32_t ld = gw2_word(live + 0x4cu), ln = gw2_word(live + 0x50u);
    fprintf(stderr, "[fx#] BEFORE live links=(0x%08x,%u)  cdo links=(0x%08x,%u,%u)\n", ld, ln, cd, cn2, cx);
    if (cd == 0u || cn2 == 0u) { fprintf(stderr, "[fx#] ABORT: CDO has no links to copy\n"); fflush(stderr); return; }
    if (ld != 0u) { fprintf(stderr, "[fx#] SKIP COPY: live Data already 0x%08x (would overwrite)\n", ld); }
    else { MEM32(live + 0x4cu) = cd; MEM32(live + 0x50u) = cn2; MEM32(live + 0x54u) = cx; }
    fprintf(stderr, "[fx#] AFTER  live links=(0x%08x,%u,%u) [aliases the CDO buffer - diagnostic only]\n",
            gw2_word(live + 0x4cu), gw2_word(live + 0x50u), gw2_word(live + 0x54u));
    const uint32_t ar[5] = { live, 1u, 0u, 0u, 0u };
    uint32_t eax = 0u;
    const int did = bs_guest_call(cpu, 0x00c26394u, ar, 5u, &eax);
    s_fx_fired = did ? 1 : 0;
    fprintf(stderr, "[fx#] FIRED CheckActivate(this=0x%08x,1,0,0,0) did=%d eax=0x%08x\n", live, did, eax);
    fflush(stderr);
}

/* [re2#] live XSeqEvent_RemoteEvent: links + LinkedOp target. */
static int s_re2_done = 0;

static void re2_run(void) {
    int live = 0, withlinks = 0, toMenu = 0; uint32_t menu = 0u;
    /* locate Menu first */
    for (uint32_t a = 0x04000000u; a + 0xf0u < 0x1a000000u && !menu; a += 4u) {
        if (!mp_ok(a + 0xf0u, 4u)) continue;
        if (gw2_word(a) != 0x01b34858u) continue;
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        if (strncmp(on, "Default__", 9) == 0) continue;
        if (strcmp(on, "Menu") == 0) menu = a;
    }
    for (uint32_t a = 0x04000000u; a + 0xf0u < 0x1a000000u; a += 4u) {
        if (!mp_ok(a + 0x84u, 4u)) continue;
        const uint32_t vt = gw2_word(a);
        if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;
        const uint32_t cp = gw2_word(a + 0x20u);
        if (!cp || !mp_ok(cp + 0x18u, 4u)) continue;
        char cn[64]; cn[0] = '\0'; ac_name(cp, cn, sizeof(cn));
        if (strcmp(cn, "XSeqEvent_RemoteEvent") != 0) continue;
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        if (strncmp(on, "Default__", 9) == 0) continue;
        live++;
        const uint32_t d = gw2_word(a + 0x4cu), n = gw2_word(a + 0x50u), x = gw2_word(a + 0x54u);
        if (n > 0u) withlinks++;
        uint32_t lop = 0u; char lopn[64]; lopn[0] = '\0';
        if (n > 0u && d >= 0x04000000u && d < 0x1a000000u && mp_ok(d, 0x30u)) {
            lop = gw2_word(d + 0x10u);   /* LinkedOp within a 0x30 element */
            if (lop && mp_ok(lop + 0x24u, 4u)) fo_name(lop, lopn, sizeof(lopn));
        }
        if (menu && lop == menu) toMenu++;
        if (live <= 8) fprintf(stderr, "[re2#] ev=0x%08x links=(0x%08x,%u,%u) linkedop=0x%08x opname=\"%s\"\n", a, d, n, x, lop, lopn);
    }
    fprintf(stderr, "[re2#] live=%d with_links=%d toMenu=%d menu=0x%08x (cooked exports were 15)\n", live, withlinks, toMenu, menu);
    fflush(stderr);
}

/* [mh#] class histogram of Menu's +0x6c objects + name-field validation. */
static int s_mh_done = 0;
#define MH_MAX 512
static char mh_cls[MH_MAX][40]; static int mh_n[MH_MAX]; static int mh_k = 0;

static void mh_add(const char* c) {
    for (int i = 0; i < mh_k; ++i) if (strncmp(mh_cls[i], c, 39) == 0) { mh_n[i]++; return; }
    if (mh_k >= MH_MAX) return;
    strncpy(mh_cls[mh_k], c, 39); mh_cls[mh_k][39] = '\0'; mh_n[mh_k] = 1; mh_k++;
}

static void mh_run(void) {
    uint32_t menu = 0u;
    for (uint32_t a = 0x04000000u; a + 0xf0u < 0x1a000000u && !menu; a += 4u) {
        if (!mp_ok(a + 0xf0u, 4u)) continue;
        if (gw2_word(a) != 0x01b34858u) continue;
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        if (strncmp(on, "Default__", 9) == 0) continue;
        if (strcmp(on, "Menu") == 0) menu = a;
    }
    fprintf(stderr, "[mh#] menu=0x%08x\n", menu);
    if (!menu) { fflush(stderr); return; }
    const uint32_t od = gw2_word(menu + 0x6cu), on2 = gw2_word(menu + 0x70u);
    fprintf(stderr, "[mh#] objects Num=%u\n", on2);
    int rev = 0, shown = 0;
    for (uint32_t i = 0u; i < on2 && i < 4096u; ++i) {
        if (!mp_ok(od + i * 4u, 4u)) break;
        const uint32_t p = gw2_word(od + i * 4u);
        if (!p || p < 0x04000000u || p >= 0x1a000000u) continue;
        char cn[64]; cn[0] = '\0';
        const uint32_t cp = mp_ok(p + 0x24u, 4u) ? gw2_word(p + 0x20u) : 0u;
        if (cp && mp_ok(cp + 0x18u, 4u)) ac_name(cp, cn, sizeof(cn));
        if (!cn[0]) { mh_add("?UNRESOLVED"); continue; }
        mh_add(cn);
        if (strcmp(cn, "XSeqEvent_RemoteEvent") == 0 || strcmp(cn, "SeqEvent_RemoteEvent") == 0) {
            rev++;
            if (shown < 6) { shown++;
                fprintf(stderr, "[mh#] REV obj=0x%08x links=(0x%08x,%u,%u) m2c=0x%08x\n", p,
                        gw2_word(p + 0x4cu), gw2_word(p + 0x50u), gw2_word(p + 0x54u), gw2_word(p + 0x2cu));
                fprintf(stderr, "[mh#]   NAME-BYTES +0x18=0x%08x +0x1c=0x%08x cls_path=\"%s\"\n",
                        gw2_word(p + 0x18u), gw2_word(p + 0x1cu), cn);
            }
        }
    }
    fprintf(stderr, "[mh#] distinct_classes=%d XSeqEvent_RemoteEvent_in_Menu=%d\n", mh_k, rev);
    for (int pass = 0; pass < 2; ++pass) {
        int shownc = 0;
        for (int i = 0; i < mh_k; ++i) {
            const int special = (strstr(mh_cls[i], "RemoteEvent") || strstr(mh_cls[i], "SeqEvent"));
            if (pass == 0 && !special) continue;
            if (pass == 1 && special) continue;
            if (pass == 1 && shownc >= 15) continue;
            if (pass == 1) shownc++;
            fprintf(stderr, "[mh#] cls=\"%s\" n=%d\n", mh_cls[i], mh_n[i]);
        }
    }
    fflush(stderr);
}

/* [l4#] per-class +0x4c emptiness across ALL of Menu's objects. */
static int s_l4_done = 0;
#define L4_MAX 512
static char l4_cls[L4_MAX][40]; static int l4_n[L4_MAX], l4_empty[L4_MAX], l4_filled[L4_MAX]; static int l4_k = 0;

static void l4_add(const char* c, int filled) {
    for (int i = 0; i < l4_k; ++i) if (strncmp(l4_cls[i], c, 39) == 0) { l4_n[i]++; if (filled) l4_filled[i]++; else l4_empty[i]++; return; }
    if (l4_k >= L4_MAX) return;
    strncpy(l4_cls[l4_k], c, 39); l4_cls[l4_k][39] = '\0';
    l4_n[l4_k] = 1; l4_filled[l4_k] = filled ? 1 : 0; l4_empty[l4_k] = filled ? 0 : 1; l4_k++;
}

static void l4_run(void) {
    uint32_t menu = 0u;
    for (uint32_t a = 0x04000000u; a + 0xf0u < 0x1a000000u && !menu; a += 4u) {
        if (!mp_ok(a + 0xf0u, 4u)) continue;
        if (gw2_word(a) != 0x01b34858u) continue;
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        if (strncmp(on, "Default__", 9) == 0) continue;
        if (strcmp(on, "Menu") == 0) menu = a;
    }
    if (!menu) { fprintf(stderr, "[l4#] no Menu\n"); fflush(stderr); return; }
    const uint32_t od = gw2_word(menu + 0x6cu), on2 = gw2_word(menu + 0x70u);
    int total = 0, filled_total = 0;
    uint32_t psf = 0u, are = 0u;
    for (uint32_t i = 0u; i < on2 && i < 4096u; ++i) {
        if (!mp_ok(od + i * 4u, 4u)) break;
        const uint32_t p = gw2_word(od + i * 4u);
        if (!p || p < 0x04000000u || p >= 0x1a000000u) continue;
        char cn[64]; cn[0] = '\0';
        const uint32_t cp = mp_ok(p + 0x24u, 4u) ? gw2_word(p + 0x20u) : 0u;
        if (cp && mp_ok(cp + 0x18u, 4u)) ac_name(cp, cn, sizeof(cn));
        if (!cn[0]) continue;
        total++;
        const uint32_t n = gw2_word(p + 0x50u);
        const int f = (n > 0u);
        if (f) filled_total++;
        l4_add(cn, f);
        if (strcmp(cn, "XSeqAct_PlayScreenFlow") == 0 && !psf) psf = p;
        if (strcmp(cn, "XSeqAct_ActivateRemoteEvent") == 0 && !are) are = p;
    }
    fprintf(stderr, "[l4#] menu=0x%08x objects=%d with_links=%d empty=%d\n", menu, total, filled_total, total - filled_total);
    for (int pass = 0; pass < 2; ++pass) {
        int shown = 0;
        for (int i = 0; i < l4_k; ++i) {
            const int seq = (strstr(l4_cls[i], "Seq") != 0);
            if (pass == 0 && !seq) continue;
            if (pass == 1 && seq) continue;
            if (pass == 1 && shown >= 15) continue;
            if (pass == 1) shown++;
            fprintf(stderr, "[l4#] cls=\"%s\" n=%d empty=%d filled=%d\n", l4_cls[i], l4_n[i], l4_empty[i], l4_filled[i]);
        }
    }
    if (psf) fprintf(stderr, "[l4#] PlayScreenFlow 0x%08x m94=0x%08x m4c=(0x%08x,%u,%u)\n",
                     psf, gw2_word(psf + 0x94u), gw2_word(psf + 0x4cu), gw2_word(psf + 0x50u), gw2_word(psf + 0x54u));
    else fprintf(stderr, "[l4#] PlayScreenFlow NOT FOUND\n");
    if (are) fprintf(stderr, "[l4#] ActivateRemoteEvent 0x%08x m2c=0x%08x m4c=(0x%08x,%u,%u) m94=(0x%08x,%u,%u)\n",
                     are, gw2_word(are + 0x2cu), gw2_word(are + 0x4cu), gw2_word(are + 0x50u), gw2_word(are + 0x54u),
                     gw2_word(are + 0x94u), gw2_word(are + 0x98u), gw2_word(are + 0x9cu));
    else fprintf(stderr, "[l4#] ActivateRemoteEvent NOT FOUND\n");
    fflush(stderr);
}

/* [pp#] property chain walk with the corrected FName-pair resolution. */
static int s_pp_done = 0;

static void pp_name(uint32_t p, char* out, size_t cap) {
    /* Same resolution as ac_name(): 0x01c3ccf0 is the ENTRY-POINTER table,
       idx = low 20 bits of the FName dword at +0x18. */
    out[0] = '\0';
    const uint32_t table = gw2_word(0x01c3ccf0u);
    if (!table || !mp_ok(table, 4u)) { snprintf(out, cap, "UNRESOLVED(table)"); return; }
    const uint32_t idx = gw2_word(p + 0x18u) & 0x000FFFFFu;
    if (!idx) { snprintf(out, cap, "(empty)"); return; }
    const uint32_t slot = table + idx * 4u;
    if (!mp_ok(slot, 4u)) { snprintf(out, cap, "UNRESOLVED(idx=0x%x)", idx); return; }
    const uint32_t entry = gw2_word(slot);
    if (!entry || !mp_ok(entry, 0x14u)) { snprintf(out, cap, "UNRESOLVED(idx=0x%x)", idx); return; }
    const int wide = (MEM8(entry + 8u) & 1u) != 0;
    size_t n = 0u;
    for (; n + 1u < cap && n < 48u; ++n) {
        const uint32_t at = entry + 0x10u + (uint32_t)n * (wide ? 2u : 1u);
        if (!mp_ok(at, wide ? 2u : 1u)) break;
        const uint32_t ch = wide ? MEM16(at) : MEM8(at);
        if (!ch) break;
        out[n] = (ch < 0x80u) ? (char)ch : '?';
    }
    out[n] = '\0';
}

static void pp_one(const char* want) {
    uint32_t cls = 0u;
    for (uint32_t a = 0x04000000u; a + 0x88u < 0x1a000000u && !cls; a += 4u) {
        if (!mp_ok(a + 0x88u, 4u)) continue;
        char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
        if (strncmp(on, "Default__", 9) != 0) continue;
        const uint32_t cp = mp_ok(a + 0x24u, 4u) ? gw2_word(a + 0x20u) : 0u;
        if (!cp || !mp_ok(cp + 0x24u, 4u)) continue;
        char ccn[64]; ccn[0] = '\0'; ac_name(cp, ccn, sizeof(ccn));
        if (strcmp(ccn, want) == 0) cls = cp;
    }
    if (!cls) { fprintf(stderr, "[pp#] cls=\"%s\" NOT FOUND\n", want); return; }
    const uint32_t head = mp_ok(cls + 0x38u, 4u) ? gw2_word(cls + 0x38u) : 0u;
    const uint32_t c0 = mp_ok(cls + 0xc4u, 4u) ? gw2_word(cls + 0xc0u) : 0u;
    fprintf(stderr, "[pp#] cls=\"%s\" class=0x%08x children=[+0x38]=0x%08x c0=0x%08x c0&4=%u\n",
            want, cls, head, c0, (c0 >> 2) & 1u);
    if (!head) { fprintf(stderr, "[pp#]   NULL chain head\n"); fflush(stderr); return; }
    uint32_t p = head; uint32_t seen[250]; int ns = 0, i = 0;
    while (p && i < 250) {
        if (p < 0x04000000u || p >= 0x1a000000u || !mp_ok(p + 0xa0u, 4u)) { fprintf(stderr, "[pp#]   p=0x%08x BAD\n", p); break; }
        int cyc = 0; for (int q = 0; q < ns; ++q) if (seen[q] == p) cyc = 1;
        if (cyc) { fprintf(stderr, "[pp#]   CYCLE\n"); break; }
        if (ns < 250) seen[ns++] = p;
        char nm[64]; pp_name(p, nm, sizeof(nm));
        fprintf(stderr, "[pp#]   %c[%d] p=0x%08x name=\"%s\" flags=0x%08x off40=0x%03x off44=0x%03x\n",
                (strncmp(nm, "OutputLinks", 11) == 0) ? '*' : ' ', i, p, nm,
                gw2_word(p + 0x34u), gw2_word(p + 0x40u), gw2_word(p + 0x44u));
        p = gw2_word(p + 0x28u); i++;
    }
    fprintf(stderr, "[pp#]   walk_end props=%d\n", i);
    fflush(stderr);
}

static void pp_run(void) {
    pp_one("SeqEvent_SequenceActivated");
    pp_one("XSeqEvent_RemoteEvent");
    pp_one("SeqAct_Interp");
}

/* [ff#] FindField<UProperty>(0x871877) / FindField<UEnum>(0x86da4f) trace. */
volatile unsigned g_ff_p = 0u, g_ff_e = 0u;
static int s_ff_n = 0;

static void ff_name(uint32_t idx_raw, char* out, size_t cap) {
    out[0] = '\0';
    const uint32_t table = gw2_word(0x01c3ccf0u);
    const uint32_t idx = idx_raw & 0x000FFFFFu;
    if (!table || !idx || !mp_ok(table + idx * 4u, 4u)) { snprintf(out, cap, "UNRESOLVED(idx=0x%x)", idx); return; }
    const uint32_t entry = gw2_word(table + idx * 4u);
    if (!entry || !mp_ok(entry, 0x14u)) { snprintf(out, cap, "UNRESOLVED(idx=0x%x)", idx); return; }
    const int wide = (MEM8(entry + 8u) & 1u) != 0;
    size_t n = 0u;
    for (; n + 1u < cap && n < 48u; ++n) {
        const uint32_t at = entry + 0x10u + (uint32_t)n * (wide ? 2u : 1u);
        if (!mp_ok(at, wide ? 2u : 1u)) break;
        const uint32_t ch = wide ? MEM16(at) : MEM8(at);
        if (!ch) break;
        out[n] = (ch < 0x80u) ? (char)ch : '?';
    }
    out[n] = '\0';
}

static void ff_trace(X86Cpu* cpu, const char* which) {
    if (s_ff_n >= 64) return;
    if (!mp_ok(cpu->esp + 12u, 4u)) return;
    const uint32_t a1 = MEM32(cpu->esp + 4u);   /* UStruct* */
    const uint32_t a2 = MEM32(cpu->esp + 8u);   /* FName (idx raw) */
    char nm[64]; ff_name(a2, nm, sizeof(nm));
    s_ff_n++;
    fprintf(stderr, "[ff#] %s class=0x%08x name_idx=0x%08x name=\"%s\" tick=%llu\n",
            which, a1, a2, nm, (unsigned long long)g_bs_tick_count);
    fflush(stderr);
}

/* [ce#] cert screen completion + what follows. */
volatile unsigned g_ce_close = 0u, g_ce_ctor = 0u, g_ce_flow = 0u, g_ce_pf = 0u, g_ce_lm = 0u;
volatile unsigned long long g_ce_close_t = 0ull;

/* [gx#] how many GFx movie objects exist at runtime, by class? */
static int s_gx_done = 0;
#define GX_MAX 64
static char gx_c[GX_MAX][44]; static int gx_n[GX_MAX]; static int gx_k = 0;
static void gx_add(const char* c) {
    for (int i = 0; i < gx_k; ++i) if (strncmp(gx_c[i], c, 43) == 0) { gx_n[i]++; return; }
    if (gx_k >= GX_MAX) return;
    strncpy(gx_c[gx_k], c, 43); gx_c[gx_k][43] = '\0'; gx_n[gx_k] = 1; gx_k++;
}

static void gx_run(void) {
    int total = 0;
    for (uint32_t a = 0x04000000u; a + 0x90u < 0x1a000000u; a += 4u) {
        if (!mp_ok(a + 0x90u, 4u)) continue;
        const uint32_t vt = gw2_word(a);
        if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;
        const uint32_t cp = gw2_word(a + 0x20u);
        if (!cp || !mp_ok(cp + 0x18u, 4u)) continue;
        char cn[64]; cn[0] = '\0'; ac_name(cp, cn, sizeof(cn));
        if (!strstr(cn, "GFx") && !strstr(cn, "Gfx")) continue;
        gx_add(cn); total++;
    }
    fprintf(stderr, "[gx#] GFx objects total=%d distinct=%d\n", total, gx_k);
    for (int i = 0; i < gx_k && i < 15; ++i)
        fprintf(stderr, "[gx#] cls=\"%s\" n=%d\n", gx_c[i], gx_n[i]);
    fflush(stderr);
}

/* [at#] is the movie-attach routine 0x005d5e60 ever called, and what does its guard return? */

static int s_at_reported = 0;

static void at_report(int tag) {
    fprintf(stderr, "[at#] tag=%d attach_0x005d5e60=%u ctor_0x005ca20c=%u\n", tag, g_at_calls, g_at_ctor);
    fflush(stderr);
}

static void at_entry(X86Cpu* cpu) {
    if (!s_at_en) return;
    if (g_at_calls <= 6u && mp_ok(cpu->esp + 12u, 4u)) {
        const uint32_t ths = MEM32(cpu->esp + 4u);
        const uint32_t a2  = MEM32(cpu->esp + 8u);
        fprintf(stderr, "[at#] ENTER attach this=0x%08x a2=0x%08x m28=0x%08x m38=0x%08x a2_1=0x%08x tick=%llu\n",
                ths, a2,
                (ths && mp_ok(ths + 0x2cu, 4u)) ? gw2_word(ths + 0x28u) : 0u,
                (ths && mp_ok(ths + 0x3cu, 4u)) ? gw2_word(ths + 0x38u) : 0u,
                (a2 && mp_ok(a2 + 8u, 4u)) ? gw2_word(a2 + 4u) : 0u,
                (unsigned long long)g_bs_tick_count);
        fflush(stderr);
    }
}
static void gfx_control(void) {
    const uint32_t eng = s_gfx_engine;
    if (!eng) {
        fprintf(stderr, "[gf#] control=MODAL_MISSING why=no-engine\n");
        fflush(stderr);
        return;
    }
    /* The two real FGFxMovie lists on FGFxEngine, per the decompile of Tick
     * (0x005c8e86). +0x334/+0x338 is the FXCachedMovieDef cache (0x10-byte
     * entries) and is deliberately NOT used here. */
    static const struct { const char* n; uint32_t off; } L[2] = {
        {"A", 0x124u}, {"B", 0x178u}
    };
    int modal_list = -1, cert_a = 0, cert_b = 0;
    uint32_t modal_movie = 0u, modal_def = 0u, modal_view = 0u;
    for (int li = 0; li < 2; ++li) {
        const uint32_t base = eng + L[li].off;
        if (!mp_ok(base, 12u)) continue;
        const uint32_t data = gw2_word(base);
        const uint32_t num  = gw2_word(base + 4u);
        const uint32_t maxn = gw2_word(base + 8u);
        fprintf(stderr, "[gf#] list=%s tick=%llu data=0x%08x num=%u max=%u\n",
                L[li].n, (unsigned long long)g_bs_tick_count, data, num, maxn);
        if (!data || num > 64u) continue;
        for (uint32_t i = 0u; i < num; ++i) {
            const uint32_t mv = gw2_word(data + i * 4u);
            if (!mv || !mp_ok(mv, 0x5cu)) {
                fprintf(stderr, "[gf#] el list=%s i=%u movie=0x%08x unreadable\n",
                        L[li].n, i, mv);
                continue;
            }
            const uint32_t fdata = gw2_word(mv);          /* FileName.Data */
            const uint32_t fnum  = gw2_word(mv + 4u);     /* FileName.Num  */
            const uint32_t pdef  = gw2_word(mv + 0x30u);
            const uint32_t pview = gw2_word(mv + 0x34u);
            /* FileName.Data is a WIDE TCHAR*: macOS i386 TCHAR is 4 bytes, so this
             * is UTF-32LE. Print printable=N so garbage cannot pass as a name. */
            char nm[160]; nm[0] = '\0';
            int printable = 0;
            if (fdata) {
                size_t k = 0u;
                for (; k + 1u < sizeof(nm) && k < 120u; ++k) {
                    const uint32_t at = fdata + (uint32_t)k * 4u;
                    if (!mp_ok(at, 4u)) break;
                    const uint32_t ch = gw2_word(at);
                    if (!ch) break;
                    if (ch >= 0x20u && ch < 0x7fu) { nm[k] = (char)ch; printable++; }
                    else nm[k] = '?';
                }
                nm[k] = '\0';
            }
            fprintf(stderr, "[gf#] el list=%s i=%u movie=0x%08x name=\"%s\"(printable=%d,num=%u) pDef=0x%08x pView=0x%08x\n",
                    L[li].n, i, mv, nm, printable, fnum, pdef, pview);
            if (printable >= 4) {
                if (strstr(nm, "ModalDialog_Oct22_Data")) {
                    modal_list = li; modal_movie = mv; modal_def = pdef; modal_view = pview;
                }
                if (strstr(nm, "CertUtilityScreen_Dec01_Data")) {
                    if (li == 0) cert_a = 1; else cert_b = 1;
                }
            }
        }
    }
    if (modal_list >= 0) {
        fprintf(stderr, "[gf#] control=MODAL_FOUND list=%s movie=0x%08x pDef=0x%08x pView=0x%08x\n",
                modal_list == 0 ? "A" : "B", modal_movie, modal_def, modal_view);
    } else {
        fprintf(stderr, "[gf#] control=MODAL_MISSING\n");
    }
    fprintf(stderr, "[gf#] cert in_A=%d in_B=%d\n", cert_a, cert_b);
    fflush(stderr);
}
static void fe_ladder_after_load(uint32_t def) {
    if (def) s_fe_cert_def = def;
}

static void fe_ladder2(void) {
    const uint32_t def = s_fe_cert_def;
    const uint32_t eng = def ? gw2_word(def + 0x10u) : 0u;   /* owner/engine back-pointer */
    uint32_t open_n = 0u, rt_n = 0u, adv = 0u, draw = 0u;
    if (def && mp_ok(def, 0x100u)) {
        adv  = gw2_word(def + 0x44u);
        draw = gw2_word(def + 0x48u);
        open_n = gw2_word(def + 0x50u);
        rt_n   = gw2_word(def + 0x54u);
    }
    s_fe_adv0 = adv; s_fe_draw0 = draw;
    fprintf(stderr, "[fe#] open=%u rt=%u def=0x%08x eng=0x%08x adv=%u draw=%u tick=%llu\n",
            open_n, rt_n, def, eng, adv, draw, (unsigned long long)g_bs_tick_count);
    fflush(stderr);
}
static void fe_ladder_OLD(uint32_t cert_def) {
    /* The GFx engine singleton the earlier tasks used is [0x01bc0048]. OpenMovies is a
     * TArray<FGFxMovie*>; RenderTextures is the movie's render-target set. Read both
     * defensively and print what the object actually contains rather than assume. */
    const uint32_t eng = gw2_word(0x01bc0048u);
    uint32_t open_n = 0u, rt_n = 0u;
    if (eng && mp_ok(eng, 0x100u)) {
        for (uint32_t off = 0u; off + 12u <= 0x100u; off += 4u) {
            const uint32_t data = gw2_word(eng + off);
            const uint32_t num  = gw2_word(eng + off + 4u);
            const uint32_t maxn = gw2_word(eng + off + 8u);
            if (num >= 1u && num <= 16u && maxn >= num && maxn <= 64u &&
                data && mp_ok(data, 4u) && gw2_word(data)) {
                if (!open_n) open_n = num;
                else if (!rt_n) { rt_n = num; break; }
            }
        }
    }
    fprintf(stderr, "[fe#] open=%u rt=%u def=0x%08x eng=0x%08x tick=%llu\n",
            open_n, rt_n, cert_def, eng, (unsigned long long)g_bs_tick_count);
    fflush(stderr);
}
static void sample_chain(X86Cpu* cpu, uint32_t target_vma) {
    if (!s_ch_on) return;
    switch (target_vma) {
    case 0x005d5e60u: ch_entry(cpu, target_vma, 0); break;
    case 0x01134e64u: {   /* screen-flow queue drain */
        if (s_q_on) q_note_drain(cpu);
        break; }
    case 0x00c25722u: __atomic_fetch_add(&g_av_col, 1u, __ATOMIC_RELAXED); /* fallthrough */
    case 0x00c2399eu: case 0x00c25afeu: case 0x00c25b6eu:
    case 0x00c23f1au: case 0x00c248ccu: case 0x00c24b0eu: case 0x00c34fdcu: {
        if (target_vma == 0x00c24b0eu) { if (__atomic_fetch_add(&g_sa_hits, 1u, __ATOMIC_RELAXED) == 0u) g_sa_first = (unsigned long long)g_bs_tick_count; sa_entry(cpu); }
        for (int q = 0; q < 8; ++q) {
            if (k_seq_fn[q] != target_vma) continue;
            const unsigned long long now2 = (unsigned long long)g_bs_tick_count;
            if (__atomic_fetch_add(&c_seq[q], 1u, __ATOMIC_RELAXED) == 0u) t_seq[q] = now2;
            break;
        }
        break; }
    case 0x00c25642u: { __atomic_fetch_add(&g_bs_p1_a4_hits, 1u, __ATOMIC_RELAXED); cc_entry(cpu); dv_entry(cpu); break; }
    case 0x00c2618au: { if (__atomic_fetch_add(&g_ac_hits, 1u, __ATOMIC_RELAXED) == 0u) g_ac_first = (unsigned long long)g_bs_tick_count; ac_entry(cpu); break; }
    case 0x00c26394u: { if (__atomic_fetch_add(&g_av_chk, 1u, __ATOMIC_RELAXED) == 0u) g_av_chk_t = (unsigned long long)g_bs_tick_count; re_note(cpu, "CheckActivate"); break; }
    case 0x00f9bc3eu: { if (__atomic_fetch_add(&g_ce_close, 1u, __ATOMIC_RELAXED) == 0u) g_ce_close_t = (unsigned long long)g_bs_tick_count; break; }
    case 0x013a542cu: { __atomic_fetch_add(&g_ce_ctor, 1u, __ATOMIC_RELAXED); break; }
    case 0x00871877u: { __atomic_fetch_add(&g_ff_p, 1u, __ATOMIC_RELAXED); if (s_ff_en) ff_trace(cpu, "FindField<UProperty>"); break; }
    case 0x0086da4fu: { __atomic_fetch_add(&g_ff_e, 1u, __ATOMIC_RELAXED); if (s_ff_en) ff_trace(cpu, "FindField<UEnum>"); break; }
    case 0x011c0042u: { if (__atomic_fetch_add(&g_sn_act, 1u, __ATOMIC_RELAXED) == 0u) g_sn_first = (unsigned long long)g_bs_tick_count; sn_note(cpu, "ActiveRemoteEvent::Activate"); break; }
    case 0x00bea030u: { __atomic_fetch_add(&g_sn_tu, 1u, __ATOMIC_RELAXED); sn_note(cpu, "PerformTitleUpdate"); break; }
    case 0x00c3514au: { __atomic_fetch_add(&g_re_op, 1u, __ATOMIC_RELAXED); if (__atomic_fetch_add(&g_re_ev, 1u, __ATOMIC_RELAXED) == 0u) g_re_first = (unsigned long long)g_bs_tick_count; re_note(cpu, "ActivateRemoteEvent"); break; }
    case 0x00c26008u: { __atomic_fetch_add(&g_av_act, 1u, __ATOMIC_RELAXED); break; }
    case 0x00c26722u: { __atomic_fetch_add(&g_av_tc, 1u, __ATOMIC_RELAXED); break; }
    case 0x00b42956u: { __atomic_fetch_add(&g_t3_uw, 1u, __ATOMIC_RELAXED); break; }
    case 0x00b426deu: { __atomic_fetch_add(&g_t3_isl, 1u, __ATOMIC_RELAXED); g_ip_armed = 1; break; }
    case 0x011d180cu: { pc_bump(&c_1d180c, &t_1d180c, "playact", target_vma); break; }
    case 0x009b295cu: { pc_bump(&c_postinit, &t_postinit, "seqobj_postinit", target_vma); break; }
    case 0x0101b060u: { pc_bump(&c_1b060, &t_1b060, "kismet_101b060", target_vma); break; }
    case 0x01134eceu: { pc_bump(&c_34ece, &t_34ece, "wrapper", target_vma); break; }
    case 0x00660404u: { fs_entry(cpu); break; }   /* FString::FString(const FString&) */
    case 0x01192688u: { __atomic_fetch_add(&s_pf_act, 1u, __ATOMIC_RELAXED); pc_bump(&c_2688, &t_2688, "onactivate", target_vma); break; }
    case 0x011926e4u: {
        __atomic_fetch_add(&s_pf_simple, 1u, __ATOMIC_RELAXED);
        if (mp_ok(cpu->esp + 12u, 4u)) s_pf_simple_arg3 = MEM32(cpu->esp + 12u);
        if (s_pf_simple <= 2u) {
            fprintf(stderr, "[pf#] RUNG3 FUN_011926e4 arg1=0x%08x arg2=0x%08x arg3=0x%08x\n",
                    MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u), s_pf_simple_arg3);
            fflush(stderr);
        }
        break; }
    case 0x0112c83eu: { __atomic_fetch_add(&s_pf_c83e, 1u, __ATOMIC_RELAXED); pc_bump(&c_2c83e, &t_2c83e, "flow_112c83e", target_vma); break; }
    case 0x0118f98au: {   /* PlayFlow itself */
        __atomic_fetch_add(&g_ce_pf, 1u, __ATOMIC_RELAXED);
        pc_bump(&c_8f98a, &t_8f98a, "playflow", target_vma);
        if (s_pfa_en) pfa_entry(cpu);
        if (s_bz_en) bz_entry(cpu, target_vma, "PlayFlow");
        break; }
    case 0x0113e354u: {
        if (s_bz_en) bz_entry(cpu, target_vma, "FUN_0113e354");
        break; }
    case 0x01193ca6u: {   /* the node's PlayFlow driver caller */
        pc_bump(&c_3ca6, &t_3ca6, "flow_add", target_vma);
        __atomic_fetch_add(&s_pf_ca6, 1u, __ATOMIC_RELAXED);
        if (s_bz_en) bz_entry(cpu, target_vma, "FUN_01193ca6");
        if (s_ca6_en) ca6_entry(cpu);
        if (s_ns_on) ns_read_node(cpu);
        break; }
    case 0x00b0f6eeu: {   /* UGameEngine::Tick: this = [esp+4] */
        if (s_vpclass_on && !s_vp_engine && mp_ok(cpu->esp + 4u, 4u))
            s_vp_engine = MEM32(cpu->esp + 4u);
        break; }   /* break, not return: the pl# one-shot runs below for this target */
    case 0x01194d9eu: {   /* UXScreenManager::InternalConstructor */
        if (s_vpclass_on) {
            const uint32_t self = mp_ok(cpu->esp + 4u, 4u) ? MEM32(cpu->esp + 4u) : 0u;
            const uint32_t oflags = (self && mp_ok(self + 8u, 4u)) ? gw2_word(self + 8u) : 0u;
            const uint32_t cdo_bit = (oflags & 0x00000008u) != 0u;
            vp_note(cdo_bit ? 2 : 1);
            if (!cdo_bit && s_vp_mgr_n < 3) s_vp_mgr[s_vp_mgr_n++] = self;
            fprintf(stderr, "[vp#] sitemgr ctor tick=%llu this=0x%08x flags=0x%08x cdo=%u caller=0x%08x\n",
                    (unsigned long long)g_bs_tick_count, self, oflags, cdo_bit,
                    mp_ok(cpu->esp, 4u) ? MEM32(cpu->esp) : 0u);
            fflush(stderr);
        }
        break; }
    case 0x005cd840u: {   /* the real TArray::Add (IAT slot 0x1a4839c -> here) */
        if (s_gfx_on && (unsigned long long)g_bs_tick_count <= 5ull) {
            const uint32_t dest = mp_ok(cpu->esp + 4u, 4u) ? MEM32(cpu->esp + 4u) : 0u;
            const uint32_t d = (dest && mp_ok(dest, 12u)) ? gw2_word(dest) : 0u;
            const uint32_t n2 = (dest && mp_ok(dest, 12u)) ? gw2_word(dest + 4u) : 0u;
            const uint32_t m2 = (dest && mp_ok(dest, 12u)) ? gw2_word(dest + 8u) : 0u;
            fprintf(stderr, "[gf#] add dest=0x%08x data=0x%08x num=%u max=%u tick=%llu ret=0x%08x\n",
                    dest, d, n2, m2, (unsigned long long)g_bs_tick_count,
                    mp_ok(cpu->esp, 4u) ? MEM32(cpu->esp) : 0u);
            fflush(stderr);
        }
        break; }
    case 0x005c8e86u: {   /* FGFxEngine::Tick: engine = MEM32(esp+4) */
        if (s_gfx_on && !s_gfx_cmp_done && mp_ok(cpu->esp + 4u, 4u)) {
            s_gfx_tick_engine = MEM32(cpu->esp + 4u);
            if (s_gfx_engine) {
                s_gfx_cmp_done = 1;
                fprintf(stderr, "[gf#] engine loader=0x%08x tick=0x%08x same=%d\n",
                        s_gfx_engine, s_gfx_tick_engine,
                        s_gfx_engine == s_gfx_tick_engine ? 1 : 0);
                fflush(stderr);
            }
        }
        break; }
    case 0x005ca20cu: {   /* LoadMovie; on tick>=3 also walk its chain (modal raiser) */
        if (s_gfx_on && (unsigned long long)g_bs_tick_count <= 5ull && mp_ok(cpu->esp + 4u, 4u)) {
            /* TArray::Add (0x013f0602) is an indirect thunk (`jmp [0x1a4839c]`), so the
             * call hook never sees it. Observe its destination instead: the loader does
             * `lea eax,[ebx+0x334]` and passes it as `this`, so report the engine's
             * array header at the moment the movie is added. */
            const uint32_t e2 = MEM32(cpu->esp + 4u);
            if (e2 && mp_ok(e2 + 0x334u, 12u))
                fprintf(stderr, "[gf#] add dest=0x%08x (engine+0x334) data=0x%08x num=%u max=%u tick=%llu\n",
                        e2 + 0x334u, gw2_word(e2 + 0x334u), gw2_word(e2 + 0x338u),
                        gw2_word(e2 + 0x33cu), (unsigned long long)g_bs_tick_count);
            fflush(stderr);
        }
        if (s_gfx_on) {
            /* A previous LoadSwfMovie's def is readable from the movie object the
             * loader just built: the loader stores it at +0x30 before we get here only
             * on the NEXT iteration, so map the pending name now via that object. */
            if (s_gfx_pending_name[0] && !s_gfx_pending_def_now) {
                s_gfx_pending_def_now = 1;   /* one-shot marker, see below */
            }
        }
        if (s_gfx_on && !s_gfx_engine && mp_ok(cpu->esp + 4u, 4u)) {
            /* The callee's this pointer as the funnel passes it (pushed at 0x005d5ec5).
             * The funnel obtains it as MEM32(MEM32(0x1a3d5c8)) -- two derefs -- so record
             * BOTH and use the funnel's own value rather than an assumption. */
            const uint32_t thisp = MEM32(cpu->esp + 4u);
            const uint32_t g1 = gw2_word(0x01a3d5c8u);
            const uint32_t g2 = (g1 && mp_ok(g1, 4u)) ? gw2_word(g1) : 0u;
            s_gfx_engine = thisp;
            fprintf(stderr, "[gf#] engine captured this=0x%08x global[0x1a3d5c8]=0x%08x deref=0x%08x tick=%llu\n",
                    thisp, g1, g2, (unsigned long long)g_bs_tick_count);
            fflush(stderr);
        }
        if (s_eh_throws > s_eh_catches) s_eh_catches++;   /* control resumed past a throw */
        ch_entry(cpu, target_vma, 1);
        if ((unsigned long long)g_bs_tick_count >= 3ull) {
            uint32_t rets[BS_CH_MAXFRAMES]; int trunc = 0;
            const int nf = ch_walk_frames(cpu->ebp, rets, &trunc);
            fprintf(stderr, "[th#] modal-chain tick=%llu esp=0x%08x frames=%d truncated=%d",
                    (unsigned long long)g_bs_tick_count, cpu->ebp, nf, trunc);
            for (int i = 0; i < nf; ++i) fprintf(stderr, " frame#%d ret=0x%08x", i, rets[i]);
            fprintf(stderr, "\n");
            fflush(stderr);
        }
        break; }
    case 0x005c9c5cu: {   /* LoadSwfMovie: depth counter + args */
        ch_entry(cpu, target_vma, 2);
        /* remember the movie object this call is about, for the ladder */
        if (mp_ok(cpu->esp + 4u, 4u)) fe_ladder_after_load(MEM32(cpu->esp + 4u));
        if (s_gfx_on) {
            /* R4: remember the movie name this load is for, so the def it returns can
             * be mapped. a1 ([esp+8]) is the name/definition argument at this call. */
            const uint32_t ndef = mp_ok(cpu->esp + 8u, 4u) ? MEM32(cpu->esp + 8u) : 0u;
            char nm[72]; nm[0] = '\0';
            /* The name is a WIDE string on this build: decode UTF-16LE, not ASCII
             * (ASCII yields one character -- the same trap Task 4 hit). */
            if (ndef) th_read_tstr(ndef, 1, nm, sizeof(nm));
            if (!nm[0] && ndef && mp_ok(ndef, 4u)) {
                const uint32_t p = MEM32(ndef);
                if (p) th_read_tstr(p, 0, nm, sizeof(nm));
            }
            s_gfx_pending_name_def = ndef;
            snprintf(s_gfx_pending_name, sizeof(s_gfx_pending_name), "%s", nm);
            fprintf(stderr, "[gf#] pending name=\"%s\" arg1=0x%08x tick=%llu\n",
                    nm, ndef, (unsigned long long)g_bs_tick_count);
            fflush(stderr);
        }
        s_th_lswf_entries++;
        s_th_lswf_depth++;
        const uint32_t sp = cpu->esp;
        const uint32_t a0 = mp_ok(sp + 4u, 4u) ? MEM32(sp + 4u) : 0u;
        const uint32_t a1 = mp_ok(sp + 8u, 4u) ? MEM32(sp + 8u) : 0u;
        const uint32_t a2 = mp_ok(sp + 12u, 4u) ? MEM32(sp + 12u) : 0u;
        char s0[128], s1[128]; s0[0] = s1[0] = '\0';
        th_read_tstr(a0, 0, s0, sizeof(s0));
        th_read_tstr(a1, 0, s1, sizeof(s1));
        fprintf(stderr, "[th#] lswf tick=%llu depth=%d n=%llu a0=0x%08x(\"%s\") a1=0x%08x(\"%s\") a2=0x%08x\n",
                (unsigned long long)g_bs_tick_count, s_th_lswf_depth, s_th_lswf_entries,
                a0, s0, a1, s1, a2);
        fflush(stderr);
        break; }
    case 0x005d6274u: ch_entry(cpu, target_vma, 3); break;
    case 0x013ef8dcu: {   /* FSOpenFork(ref_vma, nameLen, name_vma, perm, out) */
        /* arg0 (ref_vma) is the resolved FSRef/CFURL the shim turns into a path; the
         * name at arg2 is only a hint. Record the LAST string we can read from either,
         * plus the shim's own line in the log, so the ring is never the only witness. */
        const uint32_t ref_vma  = mp_ok(cpu->esp + 4u, 4u)  ? MEM32(cpu->esp + 4u)  : 0u;
        const uint32_t name_vma = mp_ok(cpu->esp + 12u, 4u) ? MEM32(cpu->esp + 12u) : 0u;
        const uint32_t name_len = mp_ok(cpu->esp + 8u, 4u)  ? MEM32(cpu->esp + 8u)  : 0u;
        th_note_open(name_vma, name_len);
        th_note_open(ref_vma, 160u);
        break; }
    case 0x013ec906u: {   /* _SteamRemoteStorage (B) */
        s_th_steam_calls++;
        if (!s_th_steam_first_tick) s_th_steam_first_tick = (unsigned long long)g_bs_tick_count;
        const uint32_t r = mp_ok(cpu->esp, 4u) ? MEM32(cpu->esp) : 0u;
        fprintf(stderr, "[th#] steam tick=%llu n=%llu caller=0x%08x\n",
                (unsigned long long)g_bs_tick_count, s_th_steam_calls, r);
        fflush(stderr);
        break; }
    case 0x01404cc6u: /* ___cxa_throw */
        s_eh_throws++;
        fprintf(stderr, "[eh#] throw tick=%llu n=%llu ret=0x%08x\n",
                (unsigned long long)g_bs_tick_count, s_eh_throws,
                mp_ok(cpu->esp, 4u) ? MEM32(cpu->esp) : 0u);
        th_decode_throw(cpu->esp);
        th_dump_ring("throw");
        ch_throw_hook(target_vma, cpu->ebp); break;
    case 0x013f0050u: /* __Unwind_Resume */
        ch_throw_hook(target_vma, cpu->ebp); break;
    case 0x01a3b01cu: /* ___gxx_personality_v0 */
        s_eh_personality_calls++;
        if (s_eh_personality_calls <= 5u)
            fprintf(stderr, "[eh#] personality calls=%llu tick=%llu\n",
                    s_eh_personality_calls, (unsigned long long)g_bs_tick_count);
        break;
    default: break;
    }
    /* The modal (LoadSwfMovie for ModalDialog) is what we date. */
    /* The verdict is emitted at END OF RUN (bs_ch_alarm_chain), not at a fixed tick:
     * a tick-12 emit freezes before any late modal, which is exactly what hid arm 3's
     * tick-52 load in round 1. */
    (void)s_ch_verdict_done;
    /* Reentrancy: x86_call re-enters this hook, so the state must reach a terminal value
     * BEFORE the call, and the call must be guarded by a distinct state. 0=waiting,
     * 1=preflight-done, 2=preflight-failed(terminal), 3=call-done(terminal). */
    const int at_tick_entry = (target_vma == 0x00b0f6eeu);
    if (s_pl_on && at_tick_entry && !s_pl_busy && s_pl_state == 0 && (unsigned long long)g_bs_tick_count >= 60ull) {
        const uint32_t r = pl_preflight();
        if (!r) {
            s_pl_state = 2;
            fprintf(stderr, "[pl#] verdict=UNSAFE reason=FUN_0128bc06 chain yields NULL\n");
            fflush(stderr);
        } else {
            s_pl_state = 1;
            fprintf(stderr, "[pl#] preflight ok ret=0x%08x\n", r);
            fflush(stderr);
        }
    }
    if (s_pl_on && at_tick_entry && !s_pl_busy && s_pl_state == 1) {
        s_pl_busy = 1;
        s_pl_state = 3;   /* terminal BEFORE the call, so re-entry cannot repeat it */
        /* FUN_01134ece(a1, a2) = PlayFlow(a2, a1): a1 = pc, a2 = flow. cdecl, so push
         * right-to-left: [esp]=a1(pc), [esp+4]=a2(flow), [esp+8]=return address. */
        const uint32_t saved_esp = cpu->esp;
        const uint32_t ret_sentinel = 0x0F1A5EEDu;
        cpu->esp -= 4u; MEM32(cpu->esp) = ret_sentinel;   /* return address */
        /* Call PlayFlow DIRECTLY: FUN_0118f98a(flow, pc) -- flow first, pc second. */
        cpu->esp -= 4u; MEM32(cpu->esp) = 0x17a58090u;    /* arg2 = pc */
        cpu->esp -= 4u; MEM32(cpu->esp) = 0x14ff0970u;    /* arg1 = flow */
        fprintf(stderr, "[pl#] CALL PlayFlow FUN_0118f98a(flow=0x14ff0970, pc=0x17a58090) esp=0x%08x\n", cpu->esp);
        fprintf(stderr, "[pl#]   reads: ebx=[esp+4]=flow  edi=[esp+8]=pc ; [ebx+0x9c]=0 ; [ebx+0x28] guarded ; [ebx+0xa0]&1 gate\n");
        fflush(stderr);
        x86_call(cpu, 0x0118f98au);
        cpu->esp = saved_esp;
        fprintf(stderr, "[pl#] RETURNED eax=0x%08x\n", cpu->eax);
        /* Resolve the manager the way PlayFlow does: FUN_0113dea8(pc). Called HERE, from the
         * tick path after the call returned -- not inside a hook, so no stale frame. */
        {
            const uint32_t sv_esp = cpu->esp;
            cpu->esp -= 4u; MEM32(cpu->esp) = 0x0F1A5EE1u;   /* return sentinel */
            /* FUN_0113e354(flow, node, ptr) calls FUN_0113dea8(param_1) where param_1 is the
             * FLOW, not the pc -- 0x113deb4 does `mov esi,[eax+0x1920]`. */
            cpu->esp -= 4u; MEM32(cpu->esp) = 0x14ff0970u;  /* flow */
            x86_call(cpu, 0x0113dea8u);
            s_ns2_mgr = (cpu->eax != 0u) ? cpu->eax : 0xFFFFFFFFu;   /* 0 -> arena scan */
            cpu->esp = sv_esp;
            fprintf(stderr, "[ns2#] FUN_0113dea8(flow) -> 0x%08x\n", s_ns2_mgr);
            fflush(stderr);
        }
        fflush(stderr);
        s_pl_busy = 0;
    }
    if (s_um_on) {
        const unsigned long long ut = (unsigned long long)g_bs_tick_count;
        /* 0x17a58090 is the XPlayerController actor index 24 from the census. */
        uint32_t pc = 0u;
        {
            const uint32_t gw = gw2_word(0x01c55b2cu);
            const uint32_t pl = (gw && mp_ok(gw + 0x3cu, 4u)) ? gw2_word(gw + 0x3cu) : 0u;
            const uint32_t dat = (pl && mp_ok(pl + 0x28u, 8u)) ? gw2_word(pl + 0x28u) : 0u;
            const uint32_t num = (pl && mp_ok(pl + 0x28u, 8u)) ? gw2_word(pl + 0x2cu) : 0u;
            for (uint32_t i = 0u; i < num && i < 64u && !pc; ++i) {
                if (!dat || !mp_ok(dat + i * 4u, 4u)) break;
                const uint32_t a = gw2_word(dat + i * 4u);
                if (!a || !mp_ok(a + 0x24u, 20u)) continue;
                const uint32_t c = gw2_word(a + 0x20u);
                if (!c || !mp_ok(c + 0x18u, 4u)) continue;
                char cn[48]; cn[0] = '\0';
                ac_name(c, cn, sizeof(cn));
                if (strstr(cn, "PlayerController")) pc = a;
            }
        }
        if (ut == 10ull && !s_um_t10) { s_um_t10 = 1; um_read("t10", pc); }
        else if (ut == 60ull && !s_um_t60) { s_um_t60 = 1; um_read("t60", pc); }
    }
    if (!s_cw_done && g_bs_watch_n > 0 && (unsigned long long)g_bs_tick_count >= 11ull) {
        s_cw_done = 1;
        cw_dump("early+11");
    }
    if (s_bi_arm && !s_pf_busy) {
        const unsigned long long bt = (unsigned long long)g_bs_tick_count;
        if (bt == 10ull && !s_bi_pc) {
            const uint32_t gw = gw2_word(0x01c55b2cu);
            const uint32_t pl = (gw && mp_ok(gw + 0x3cu, 4u)) ? gw2_word(gw + 0x3cu) : 0u;
            const uint32_t dat = (pl && mp_ok(pl + 0x28u, 8u)) ? gw2_word(pl + 0x28u) : 0u;
            const uint32_t num = (pl && mp_ok(pl + 0x28u, 8u)) ? gw2_word(pl + 0x2cu) : 0u;
            for (uint32_t i = 0u; i < num && i < 64u && !s_bi_pc; ++i) {
                if (!dat || !mp_ok(dat + i * 4u, 4u)) break;
                const uint32_t a = gw2_word(dat + i * 4u);
                if (!a || !mp_ok(a + 0x24u, 20u)) continue;
                const uint32_t c = gw2_word(a + 0x20u);
                if (!c) continue;
                char cn[64]; cn[0] = '\0'; ac_name(c, cn, sizeof(cn));
                if (strstr(cn, "PlayerController")) s_bi_pc = a;
            }
            for (uint32_t a = 0x04000000u; a + 0x30u < 0x1a000000u && !s_bi_flow; a += 4u) {
                if (!mp_ok(a + 0x20u, 4u)) continue;
                const uint32_t vt = gw2_word(a);
                if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;
                if (!(gw2_word(a + 0x18u) & 0x000FFFFFu)) continue;
                char nm[64]; nm[0] = '\0'; fo_name(a, nm, sizeof(nm));
                if (nm[0] && strcmp(nm, "InWorldMenuFlow") == 0) s_bi_flow = a;
            }
            s_bi_node = (s_bi_flow && mp_ok(s_bi_flow + 0x2cu, 4u)) ? gw2_word(s_bi_flow + 0x28u) : 0u;
            s_bi_mgr = (s_bi_pc && mp_ok(s_bi_pc + 0x1924u, 4u)) ? gw2_word(s_bi_pc + 0x1920u) : 0u;
            fprintf(stderr, "[bi#] arm=%d pc=0x%08x flow=0x%08x node=0x%08x mgr=0x%08x\n",
                    s_bi_arm, s_bi_pc, s_bi_flow, s_bi_node, s_bi_mgr);
            fflush(stderr);
        } else if (bt >= 300ull && s_bi_pc && !s_bi_done) {
            s_bi_done = 1; s_pf_busy = 1;
            { extern volatile int s_fs_en; s_fs_en = 1; }
            uint32_t eax = 0u;
            int did = 0;
            if (s_bi_arm == 1) {
                /* Invariant BEFORE the dispatch: the manager's tick-iterated list and its
                 * internal pointer. A live entry with a NULL [mgr+0xb0] is the crash shape. */
                const uint32_t mb0 = mp_ok(s_bi_mgr + 0xb4u, 4u) ? gw2_word(s_bi_mgr + 0xb0u) : 0u;
                const uint32_t d40 = mp_ok(s_bi_mgr + 0x44u, 12u) ? gw2_word(s_bi_mgr + 0x40u) : 0u;
                const uint32_t n40 = mp_ok(s_bi_mgr + 0x44u, 12u) ? gw2_word(s_bi_mgr + 0x44u) : 0u;
                const uint32_t x40 = mp_ok(s_bi_mgr + 0x44u, 12u) ? gw2_word(s_bi_mgr + 0x48u) : 0u;
                fprintf(stderr, "[h#] PRE mgr=0x%08x mgr_b0=0x%08x list Data=0x%08x Num=%u Max=%u\n",
                        s_bi_mgr, mb0, d40, n40, x40);
                if (!mb0) fprintf(stderr, "[h#] WARNING mgr_b0==0 -> a pushed entry would carry a NULL field in a tick-iterated list\n");
                fflush(stderr);
                const uint32_t a[3] = { s_bi_pc, s_bi_node, s_bi_flow + 0x2cu };
                did = bs_guest_call(cpu, 0x0113e354u, a, 3u, &eax);
                /* THE DISCRIMINATOR: did OnActivate return, or did we die inside it? */
                fprintf(stderr, "[h#] ONACTIVATE-RETURNED eax=0x%08x tick=%llu\n", eax, bt);
                {
                    const uint32_t ob = eax;
                    char ocn[64]; ocn[0] = 0;
                    uint32_t ocls = 0u;
                    if (ob && ob < 0x1a000000u && mp_ok(ob + 0x24u, 4u)) {
                        ocls = gw2_word(ob + 0x20u);
                        if (ocls && mp_ok(ocls + 0x18u, 4u)) ac_name(ocls, ocn, sizeof(ocn));
                    }
                    fprintf(stderr, "[h#] OBJ 0x%08x class=0x%08x cls_name=\"%s\"\n", ob, ocls, ocn);
                    if (ob && ob < 0x1a000000u && mp_ok(ob, 0x60u)) {
                        fprintf(stderr, "[h#] OBJ dwords:");
                        for (int k = 0; k < 24; ++k) fprintf(stderr, " %08x", gw2_word(ob + (uint32_t)k * 4u));
                        fprintf(stderr, "\n");
                        fprintf(stderr, "[h#] OBJ FileName(+0x00) Data=0x%08x Num=%d Max=%d | pDef=0x%08x pView=0x%08x LastTime=0x%08x fUpdate=0x%08x\n",
                                gw2_word(ob), (int)gw2_word(ob + 4u), (int)gw2_word(ob + 8u),
                                gw2_word(ob + 0x30u), gw2_word(ob + 0x34u),
                                gw2_word(ob + 0x38u), gw2_word(ob + 0x44u));
                    }
                    fflush(stderr);
                }
                const uint32_t mb0b = mp_ok(s_bi_mgr + 0xb4u, 4u) ? gw2_word(s_bi_mgr + 0xb0u) : 0u;
                const uint32_t n40b = mp_ok(s_bi_mgr + 0x44u, 12u) ? gw2_word(s_bi_mgr + 0x44u) : 0u;
                const uint32_t d40b = mp_ok(s_bi_mgr + 0x44u, 12u) ? gw2_word(s_bi_mgr + 0x40u) : 0u;
                fprintf(stderr, "[h#] POST list Data=0x%08x Num=%u mgr_b0=0x%08x\n", d40b, n40b, mb0b);
                if (n40b && d40b && mp_ok(d40b, 16u)) {
                    fprintf(stderr, "[h#] ENTRY bytes: %08x %08x %08x %08x\n",
                            gw2_word(d40b), gw2_word(d40b + 4u), gw2_word(d40b + 8u), gw2_word(d40b + 12u));
                }
                fflush(stderr);
            } else if (s_bi_arm == 7) { /* per-hop counters only */ }
            else if (s_bi_arm == 6) {
                /* C1: the TArray::Add alone, on [mgr+0x40]. */
                const uint32_t a[2] = { s_bi_mgr + 0x40u, 1u };
                did = bs_guest_call(cpu, 0x014020feu, a, 2u, &eax);
            } else if (s_bi_arm == 3) {
                did = bs_guest_call(cpu, 0x0128bc06u, NULL, 0u, &eax);
            } else if (s_bi_arm == 4) {
                uint32_t a[12]; for (int k = 0; k < 12; ++k) a[k] = 0u;
                a[0] = 0u; a[1] = s_bi_flow + 0x3cu;
                uint32_t u = 0u;
                if (bs_guest_call(cpu, 0x0128bc06u, NULL, 0u, &u)) { a[0] = u; did = bs_guest_call(cpu, 0x00945ccau, a, 12u, &eax); }
            } else if (s_bi_arm == 5) {
                uint32_t a[13]; for (int k = 0; k < 13; ++k) a[k] = 0u;
                a[1] = s_bi_flow + 0x54u;
                uint32_t u = 0u;
                if (bs_guest_call(cpu, 0x0128bc06u, NULL, 0u, &u)) { a[0] = u; did = bs_guest_call(cpu, 0x00939412u, a, 13u, &eax); }
            }
            fprintf(stderr, "[bi#] CALLED arm=%d did=%d eax=0x%08x tick=%llu\n", s_bi_arm, did, eax, bt);
            fflush(stderr);
            s_pf_busy = 0;
        }
    }
    { static int s_pc_once = 0;
    if (!s_pc_once && (unsigned long long)g_bs_tick_count >= 120ull) {
        s_pc_once = 1;
        fprintf(stderr, "[pc#] fn=0x011d180c hits=%u first_tick=%llu\n", c_1d180c, t_1d180c);
        fprintf(stderr, "[pc#] fn=0x0118f98a hits=%u first_tick=%llu\n", c_8f98a, t_8f98a);
        fprintf(stderr, "[pc#] fn=0x01134ece hits=%u first_tick=%llu\n", c_34ece, t_34ece);
        fprintf(stderr, "[pc#] fn=0x01192688 hits=%u first_tick=%llu\n", c_2688, t_2688);
        fprintf(stderr, "[pc#] fn=0x005ca20c hits=%u first_tick=%llu\n", c_5ca20c, t_5ca20c);
        fprintf(stderr, "[pc#] fn=0x009b295c(USequenceObject::PostInitialize) hits=%u first_tick=%llu\n", c_postinit, t_postinit);
        fprintf(stderr, "[pc#] fn=0x01193ca6(flow_add) hits=%u first_tick=%llu\n", c_3ca6, t_3ca6);
        fprintf(stderr, "[pc#] fn=0x0101b060(kismet_dispatch?) hits=%u first_tick=%llu\n", c_1b060, t_1b060);
        fprintf(stderr, "[pc#] fn=0x0112c83e(flow_112c83e) hits=%u first_tick=%llu\n", c_2c83e, t_2c83e);
        for (int q = 0; q < 8; ++q)
            fprintf(stderr, "[sq#] seqv fn=0x%08x hits=%u first_tick=%llu\n", k_seq_fn[q], c_seq[q], t_seq[q]);
        fflush(stderr);
    } }
    /* Fire on the EXACT tick, once per sample, so intermediate ticks are not skipped. */
    if (s_ar_en) {
        static int s_ar_seen[4] = {0,0,0,0};
        const unsigned long long now = (unsigned long long)g_bs_tick_count;
        for (int k = 0; k < 4; ++k) {
            if (!s_ar_seen[k] && now >= k_ar_ticks[k]) {
                s_ar_seen[k] = 1;
                ar_sample(k_ar_ticks[k]);
            }
        }
    }
    if (s_kn_en && !s_kn_done && (unsigned long long)g_bs_tick_count >= 60ull) {
        s_kn_done = 1;
        kn_census();
    }
    if (s_sq_en && !s_sq_done && (unsigned long long)g_bs_tick_count >= 60ull) {
        s_sq_done = 1;
        sq_census();
    }
    if (s_lv_en && !s_lv_done && (unsigned long long)g_bs_tick_count >= 60ull) {
        s_lv_done = 1;
        lv_check();
    }
    if (s_t3_en) { static int s_t3_seen = -1;
        if ((int)(unsigned)g_t3_uw != s_t3_seen) { s_t3_seen = (int)(unsigned)g_t3_uw; t3_line(s_t3_seen); } }
    if (s_e5_en) {
        const int etk = (int)(unsigned)g_t3_uw;
        if (etk >= 1 && etk <= 2 && etk != s_e5_last) { s_e5_last = etk; e5_line(etk); }
    }
    if (s_gd_en) {
        const int gtk = (int)(unsigned)g_t3_uw;
        if ((gtk == 1 || gtk == 2) && gtk != s_gd_last) { s_gd_last = gtk; gd_line(gtk); }
    }
    if (s_at_en) {
        if (!s_at_reported && (unsigned long long)g_bs_tick_count >= 5ull) at_report(5);
        if (s_at_reported == 1 && (unsigned long long)g_bs_tick_count >= 60ull) { s_at_reported = 2; at_report(60); } }
    if (s_gx_en && !s_gx_done && (unsigned long long)g_bs_tick_count >= 30ull) { s_gx_done = 1; gx_run(); }
    if (s_ce_en) { static int s_ce_rep = 0;
        if (!s_ce_rep && (unsigned long long)g_bs_tick_count >= 60ull) { s_ce_rep = 1;
            fprintf(stderr, "[ce#] TOTAL cert_close=%u(first_tick=%llu) cert_ctor=%u OnClose=%u PlayFlow=%u LoadMovie=%u\n",
                    g_ce_close, g_ce_close_t, g_ce_ctor, g_ce_flow, g_ce_pf, g_ce_lm); fflush(stderr); } }
    if (s_ff_en) { static int s_ff_rep = 0;
        if (!s_ff_rep && (unsigned long long)g_bs_tick_count >= 60ull) { s_ff_rep = 1;
            fprintf(stderr, "[ff#] TOTAL UProperty=%u UEnum=%u\n", g_ff_p, g_ff_e); fflush(stderr); } }
    if (s_pp_en && !s_pp_done && (unsigned long long)g_bs_tick_count >= 60ull) { s_pp_done = 1; pp_run(); }
    if (s_l4_en && !s_l4_done && (unsigned long long)g_bs_tick_count >= 60ull) { s_l4_done = 1; l4_run(); }
    if (s_mh_en && !s_mh_done && (unsigned long long)g_bs_tick_count >= 60ull) { s_mh_done = 1; mh_run(); }
    if (s_re2_en && !s_re2_done && (unsigned long long)g_bs_tick_count >= 60ull) { s_re2_done = 1; re2_run(); }
    if (s_fx_en) { static int s_fx_rep = 0;
        if (!s_fx_done && (unsigned long long)g_bs_tick_count >= 60ull && !s_fx_rep) { s_fx_rep = 1; fx_run(cpu); }
        if (!s_fx_done && s_fx_rep && (unsigned long long)g_bs_tick_count >= 100ull) { s_fx_done = 1;
            fprintf(stderr, "[fx#] RESULT fired=%d menu_act=%u flow=%u playflow=%u onactivate=%u loadmovie=%u\n",
                    s_fx_fired, g_rs_menu_act, g_rs_flow, g_rs_pf, g_rs_oa, g_rs_lm); fflush(stderr); } }
    if (s_rs_en) { static int s_rs_rep = 0;
        if (!s_rs_done && (unsigned long long)g_bs_tick_count >= 60ull && !s_rs_rep) { s_rs_rep = 1; rs_run(cpu); }
        if (!s_rs_done && s_rs_rep && (unsigned long long)g_bs_tick_count >= 100ull) { s_rs_done = 1; rs_report(); } }
    if (s_sn_en) { static int s_sn_done = 0;
        if (!s_sn_done && (unsigned long long)g_bs_tick_count >= 60ull) { s_sn_done = 1;
            fprintf(stderr, "[sn#] TOTAL ActiveRemoteEvent_Activate=%u first_tick=%llu PerformTitleUpdate=%u\n", g_sn_act, g_sn_first, g_sn_tu); fflush(stderr); } }
    if (s_re_en) { static int s_re_done = 0;
        if (!s_re_done && (unsigned long long)g_bs_tick_count >= 60ull) { s_re_done = 1;
            fprintf(stderr, "[re#] TOTAL ActivateRemoteEvent=%u first_tick=%llu\n", g_re_op, g_re_first); fflush(stderr); } }
    if (s_sa_en) { static int s_sa_done = 0;
        if (!s_sa_done && (unsigned long long)g_bs_tick_count >= 60ull) { s_sa_done = 1;
            fprintf(stderr, "[sa#] TOTAL hits=%u first_tick=%llu\n", g_sa_hits, g_sa_first); fflush(stderr); } }
    if (s_ac_en) { static int s_ac_done = 0;
        if (!s_ac_done && (unsigned long long)g_bs_tick_count >= 60ull) { s_ac_done = 1;
            fprintf(stderr, "[ac#] TOTAL hits=%u first_tick=%llu\n", g_ac_hits, g_ac_first);
            fprintf(stderr, "[ac#] Menu event count enumerated=%d\n", s_ac_nmev);
            fflush(stderr); } }
    if (s_av_en) { static int s_av_done = 0;
        if (!s_av_done && (unsigned long long)g_bs_tick_count >= 60ull) { s_av_done = 1; av_report(); } }
    if (s_cf_en && !s_cf_done && (unsigned long long)g_bs_tick_count >= 2ull) { s_cf_done = 1; cf_fix(); }
    if (s_pl_en && !s_pl_done && (unsigned long long)g_bs_tick_count >= 2ull) { s_pl_done = 1; pl_run(); }
    if (s_pc2_en && !s_pc2_done && (unsigned long long)g_bs_tick_count >= 2ull) { s_pc2_done = 1; pc2_census(); }
    if (s_op_en && !s_op_done && (unsigned long long)g_bs_tick_count >= 2ull) { s_op_done = 1; op_census(); }
    if (s_ol_en && !s_ol_done && (unsigned long long)g_bs_tick_count >= 2ull) { s_ol_done = 1; ol_run(); }
    if (s_ch2_en && !s_ch2_done && (unsigned long long)g_bs_tick_count >= 2ull) { s_ch2_done = 1; ch2_run(); }
    if (s_dv_en) { static int s_dv_done = 0;
        if (!s_dv_done && (unsigned long long)g_bs_tick_count >= 2ull) { s_dv_done = 1; dv_frontend(); } }
    if (s_f3a_en) {
        const int tk4 = (int)(unsigned)g_t3_uw;
        if (tk4 >= 1 && tk4 <= 5 && tk4 != s_f3a_last) { s_f3a_last = tk4; f3a_line(tk4); }
    }
    if (s_gc_en) {
        const int tk3 = (int)(unsigned)g_t3_uw;
        if (tk3 >= 1 && tk3 <= 3 && tk3 != s_gc_last) { s_gc_last = tk3; gc_line(tk3); }
    }
    if (s_ip_en) {
        const int tk2 = (int)(unsigned)g_t3_uw;
        if (tk2 >= 1 && tk2 <= 10 && tk2 != s_ip_last_tick) {
            s_ip_last_tick = tk2;
            const uint32_t gw = gw2_word(0x01c55b2cu);
            const uint32_t w68 = (gw && mp_ok(gw + 0x6cu, 4u)) ? gw2_word(gw + 0x68u) : 0u;
            const uint32_t w3c = (w68 && mp_ok(w68 + 0x40u, 4u)) ? gw2_word(w68 + 0x3cu) : 0u;
            fprintf(stderr, "[ip#] tick=%d world=0x%08x ret=0x%08x w68=0x%08x w3c=0x%08x\n",
                    tk2, gw, (unsigned)g_ip_ret, w68, w3c);
            fflush(stderr);
        }
    }
    if (s_sq2_en && !s_sq2_done && (unsigned long long)g_bs_tick_count >= 60ull) {
        s_sq2_done = 1;
        sq2_probe();
    }
    if (s_lk_en && !s_lk_done && (unsigned long long)g_bs_tick_count >= 60ull) {
        s_lk_done = 1;
        lk_census();
    }
    if (s_ev_en && !s_ev_done && (unsigned long long)g_bs_tick_count >= 60ull) {
        s_ev_done = 1;
        ev_probe();
    }
    if (s_lv2_en && !s_lv2_done && (unsigned long long)g_bs_tick_count >= 60ull) {
        s_lv2_done = 1;
        lv2_probe();
    }
    if (s_tr_en && !s_tr_done && (unsigned long long)g_bs_tick_count >= 60ull) {
        s_tr_done = 1;
        tr_probe();
    }
    if (s_fc_en && !s_fc_done && (unsigned long long)g_bs_tick_count >= 60ull) {
        s_fc_done = 1;
        fc_census();
    }
    if (s_mx_en && !s_mx_done && (unsigned long long)g_bs_tick_count >= 60ull) {
        s_mx_done = 1;
        mx_census();
    }
    if (s_se_en && !s_pf_busy) {
        const unsigned long long st = (unsigned long long)g_bs_tick_count;
        if (st == 10ull && s_se_state == 0) {
            s_se_state = 1;
            const uint32_t gw = gw2_word(0x01c55b2cu);
            const uint32_t pl = (gw && mp_ok(gw + 0x3cu, 4u)) ? gw2_word(gw + 0x3cu) : 0u;
            const uint32_t dat = (pl && mp_ok(pl + 0x28u, 8u)) ? gw2_word(pl + 0x28u) : 0u;
            const uint32_t num = (pl && mp_ok(pl + 0x28u, 8u)) ? gw2_word(pl + 0x2cu) : 0u;
            for (uint32_t i = 0u; i < num && i < 64u && !se_pc; ++i) {
                if (!dat || !mp_ok(dat + i * 4u, 4u)) break;
                const uint32_t a = gw2_word(dat + i * 4u);
                if (!a || !mp_ok(a + 0x24u, 20u)) continue;
                const uint32_t c = gw2_word(a + 0x20u);
                if (!c) continue;
                char cn[64]; cn[0] = '\0'; ac_name(c, cn, sizeof(cn));
                if (strstr(cn, "PlayerController")) se_pc = a;
            }
            for (uint32_t a = 0x04000000u; a + 0x30u < 0x1a000000u && !se_flow; a += 4u) {
                if (!mp_ok(a + 0x20u, 4u)) continue;
                const uint32_t vt = gw2_word(a);
                if (vt < 0x01a3b000u || vt > 0x01cfb000u) continue;
                if (!(gw2_word(a + 0x18u) & 0x000FFFFFu)) continue;
                char nm[64]; nm[0] = '\0'; fo_name(a, nm, sizeof(nm));
                if (nm[0] && strcmp(nm, "InWorldMenuFlow") == 0) se_flow = a;
            }
            se_mgr = (se_pc && mp_ok(se_pc + 0x1924u, 4u)) ? gw2_word(se_pc + 0x1920u) : 0u;
            se_node = (se_flow && mp_ok(se_flow + 0x2cu, 4u)) ? gw2_word(se_flow + 0x28u) : 0u;
            se_snapshot("before");
        } else if (st >= s_se_call_tick && s_se_state == 1) {
            s_se_state = 2; s_pf_busy = 1;
            fprintf(stderr, "[se#] CALL_TICK=%llu\n", (unsigned long long)st);
            const uint32_t sv = cpu->esp; const uint32_t base = cpu->esp;
            const uint32_t nwords = ((base - 12u) % 16u) / 4u;
            for (uint32_t pi = 0u; pi < nwords; ++pi) { cpu->esp -= 4u; MEM32(cpu->esp) = 0u; }
            cpu->esp -= 4u; MEM32(cpu->esp) = se_pc;
            cpu->esp -= 4u; MEM32(cpu->esp) = se_flow;
            cpu->esp -= 4u; MEM32(cpu->esp) = 0x0F1A5EEDu;
            fprintf(stderr, "[se#] CALL esp%%16=%u\n", (unsigned)(cpu->esp % 16u)); fflush(stderr);
            if ((cpu->esp % 16u) == 0u) x86_call(cpu, 0x0118f98au);
            else fprintf(stderr, "[se#] ALIGN-REFUSED\n");
            cpu->esp = sv; s_pf_busy = 0;
            s_se_after_tick = st + 1ull;   /* snapshot one tick later, never inline */
        } else if (s_se_state == 2 && s_se_after_tick && st >= s_se_after_tick) {
            s_se_state = 3;
            se_snapshot("after");
        }
    }
    if (s_pf_en && !s_pf_busy) {
        const unsigned long long pft = (unsigned long long)g_bs_tick_count;
        if (pft == 10ull && s_pf_state == 0) pf_capture();
        else if (pft >= 60ull && s_pf_state == 1) {
            s_pf_busy = 1; s_pf_state = 3;
            extern unsigned g_bs_cxa_throw_count;
            s_pf_throws_before = g_bs_cxa_throw_count;
            const uint32_t sv = cpu->esp;
            /* Frame = pads + ARG_COUNT args + 1 return address. PlayFlow takes TWO args, so
             * after the pads the call-site esp is base - 4*(nwords+3). Solve for nwords.
             * A single-arg assumption here left esp%16==12 and invalidated a whole round. */
            /* Push order: nwords pads, then 2 args, then the return address. The call-site esp
             * is base - 4*(nwords+3); solve nwords so that value is 0 mod 16. */
            const uint32_t pf_args = 2u;
            const uint32_t base = cpu->esp;
            const uint32_t pf_fixed = (pf_args + 1u) * 4u;          /* args + ret */
            /* Want (base - pf_fixed - 4*nwords) % 16 == 0
             *  => 4*nwords == (base - pf_fixed) (mod 16)  => nwords = that / 4. */
            const uint32_t nwords = ((base - pf_fixed) % 16u) / 4u;
            for (uint32_t pi = 0u; pi < nwords; ++pi) { cpu->esp -= 4u; MEM32(cpu->esp) = 0u; }
            cpu->esp -= 4u; MEM32(cpu->esp) = s_pf_pc;      /* arg2 = owner */
            cpu->esp -= 4u; MEM32(cpu->esp) = s_pf_flow;    /* arg1 = flow */
            cpu->esp -= 4u; MEM32(cpu->esp) = 0x0F1A5EEDu;  /* return address */
            fprintf(stderr, "[pf#] CALL flow=0x%08x pc=0x%08x args=%u pad_words=%u esp=0x%08x esp%%16=%u\n",
                    s_pf_flow, s_pf_pc, pf_args, nwords, cpu->esp, (unsigned)(cpu->esp % 16u));
            if ((cpu->esp % 16u) != 0u) {
                fprintf(stderr, "[pf#] ALIGN-REFUSED esp=0x%08x esp%%16=%u - NOT calling\n",
                        cpu->esp, (unsigned)(cpu->esp % 16u));
                fflush(stderr);
                cpu->esp = sv;
                s_pf_busy = 0;
                s_pf_state = 6;
            }
            fflush(stderr);
            if (s_pf_state == 3) {
            x86_call(cpu, 0x0118f98au);
            s_pf_throws_after = g_bs_cxa_throw_count;
            cpu->esp = sv;
            fprintf(stderr, "[pf#] THROWS before=%u after=%u delta=%d  (eax=0x%08x IGNORED - void fn)\n",
                    s_pf_throws_before, s_pf_throws_after,
                    (int)s_pf_throws_after - (int)s_pf_throws_before, cpu->eax);
            fflush(stderr);
            s_pf_busy = 0;
            s_pf_state = 4;
            }
        } else if (s_pf_state == 4 && pft >= 70ull && !s_pf_ladder_end) {
            s_pf_ladder_end = 1;
            fprintf(stderr, "[pf#] LADDER ca6=%u onactivate=%u simple_1926e4=%u c83e=%u loadmovie=%u display=%u advance=%u\n",
                    s_pf_ca6, s_pf_act, s_pf_simple, s_pf_c83e, s_pf_load, s_pf_disp, s_pf_adv);
            fflush(stderr);
            s_pf_state = 5;
        }
    }
    if (s_gt_en && !s_gt_busy) {
        const unsigned long long gtt = (unsigned long long)g_bs_tick_count;
        if (gtt == 10ull && s_gt_state == 0) gt_capture();
        else if (gtt >= 60ull && s_gt_state == 1) {
            s_gt_busy = 1; s_gt_state = 2;
            const uint32_t sv = cpu->esp;
            /* Entry esp%16 varies between runs, so a FIXED pad cannot work: compute it.
             * After pushing 1 arg + ret the call-site esp is (esp - 8); choose pad words so
             * that final esp % 16 == 0. */
            /* We will push nwords pads + 1 arg + 1 return address = 4*(nwords+2) bytes.
             * Solve base - 4*(nwords+2) == 0 (mod 16). */
            const uint32_t base = cpu->esp;
            const uint32_t nwords = ((base - 8u) % 16u) / 4u == 0u ? 0u : (16u - ((base - 8u) % 16u)) / 4u;
            const uint32_t need = nwords * 4u;
            for (uint32_t pi = 0u; pi < nwords; ++pi) { cpu->esp -= 4u; MEM32(cpu->esp) = 0u; }
            cpu->esp -= 4u; MEM32(cpu->esp) = s_gt_pc;         /* arg0 = pc */
            cpu->esp -= 4u; MEM32(cpu->esp) = 0x0F1A5EEDu;     /* return address */
            fprintf(stderr, "[gt#] PAD words=%u need=%u\n", nwords, need);
            fprintf(stderr, "[gt#] CALL fn=0x%08x(pc=0x%08x) esp=0x%08x esp%%16=%u\n",
                    s_gt_fn, s_gt_pc, cpu->esp, (unsigned)(cpu->esp % 16u));
            fflush(stderr);
            x86_call(cpu, s_gt_fn);
            const uint32_t ret = cpu->eax;
            cpu->esp = sv;
            fprintf(stderr, "[gt#] RET fn=0x%08x ret=0x%08x gate=%s\n",
                    s_gt_fn, ret, ret ? "open" : "closed");
            fflush(stderr);
            s_gt_busy = 0;
        }
    }
    if (s_pw_en && !s_pw_busy) {
        const unsigned long long pwt = (unsigned long long)g_bs_tick_count;
        if (pwt == 10ull && s_pw_state == 0) pw_capture();
        else if (pwt >= 60ull && s_pw_state == 1) {
            s_pw_busy = 1; s_pw_state = 3;
            const uint32_t sv = cpu->esp;
            /* cdecl: build args lowest-first, then push the return address LAST so that at
             * callee entry [esp]=ret, [esp+4]=arg1, [esp+8]=arg2. The previous order put the
             * sentinel where arg1 belonged, shifting the whole frame by one word. */
            /* macOS i386 requires esp % 16 == 0 immediately before a call. Measured esp%16 was 4,
             * so one 4-byte padding word is pushed BELOW the arguments (at the highest address)
             * before building the frame. The padding is discarded by restoring sv after the call,
             * so it cannot leak into the caller's frame. */
            cpu->esp -= 4u; MEM32(cpu->esp) = 0u;          /* PAD (16-byte call alignment) */
            cpu->esp -= 4u; MEM32(cpu->esp) = s_pw_pc;    /* arg2 (highest address) */
            cpu->esp -= 4u; MEM32(cpu->esp) = s_pw_flow;  /* arg1 */
            cpu->esp -= 4u; MEM32(cpu->esp) = 0x0F1A5EEDu; /* return address -> [esp] */
            fprintf(stderr, "[pw#] ABOUT_TO_CALL flow=0x%08x pc=0x%08x tick=%llu\n",
                    s_pw_flow, s_pw_pc, (unsigned long long)g_bs_tick_count);
            fprintf(stderr, "[pw#] CALL tick=%llu flow=0x%08x owner_pc=0x%08x esp=0x%08x\n",
                    (unsigned long long)g_bs_tick_count, s_pw_flow, s_pw_pc, cpu->esp);
            fprintf(stderr, "[pw#] FRAME expect ret=0x0F1A5EED a1=0x%08x a2=0x%08x | actual [esp]=0x%08x [esp+4]=0x%08x [esp+8]=0x%08x\n",
                    s_pw_flow, s_pw_pc, MEM32(cpu->esp), MEM32(cpu->esp + 4u), MEM32(cpu->esp + 8u));
            fprintf(stderr, "[pw#] ALIGN esp=0x%08x esp%%16=%u aligned=%d pad=4\n",
                    cpu->esp, (unsigned)(cpu->esp % 16u), (cpu->esp % 16u) == 0u ? 1 : 0);
            fflush(stderr);
            x86_call(cpu, 0x0118f98au);
            fprintf(stderr, "[pw#] RETURN eax=0x%08x\n", cpu->eax);
            fflush(stderr);
            const uint32_t after = cpu->esp;
            cpu->esp = sv;   /* discard args and padding alike: no leak into the caller */
            fprintf(stderr, "[pw#] ESPRESTORE before=0x%08x after_call=0x%08x restored=0x%08x ok=%d\n",
                    sv, after, cpu->esp, (cpu->esp == sv) ? 1 : 0);
            fflush(stderr);
            s_pw_busy = 0;
        }
    }
    if (s_imo_en && !s_imo_done && (unsigned long long)g_bs_tick_count >= 10ull) {
        s_imo_done = 1;
        imo_scan();
    }
    if (s_dc_en && !s_dc_done && (unsigned long long)g_bs_tick_count >= 10ull) {
        s_dc_done = 1;
        dc_report();
    }
    if (s_vt2_en) {
        const unsigned long long vt2t = (unsigned long long)g_bs_tick_count;
        if (vt2t == 10ull && !s_vt2_got_t10) {
            s_vt2_got_t10 = 1;
            s_vt2_node = vt2_find_node();
            if (s_vt2_node && mp_ok(s_vt2_node, 4u)) {
                s_vt2_vt_t10 = gw2_word(s_vt2_node);
                if (s_vt2_vt_t10 && mp_ok(s_vt2_vt_t10 + 0x94u, 4u)) s_vt2_slot_t10 = gw2_word(s_vt2_vt_t10 + 0x94u);
            }
            fprintf(stderr, "[vt2#] t10 node=0x%08x vt=0x%08x slot94=0x%08x\n", s_vt2_node, s_vt2_vt_t10, s_vt2_slot_t10);
            fflush(stderr);
        } else if (vt2t == 55ull) {
            vt2_dump();   /* just before the tick-60 call */
        }
    }
    if (s_one_en && !s_one_busy) {
        const unsigned long long ot = (unsigned long long)g_bs_tick_count;
        if (ot == 10ull && s_one_state == 0) { s_one_state = 9; one_capture(); if (s_one_state == 1) s_one_state = 1; else if (s_one_state != 2) s_one_state = 0; }
        else if (ot >= 60ull && s_one_state == 1) {
            s_one_busy = 1; s_one_state = 3;
            const uint32_t sv = cpu->esp;
            cpu->esp -= 4u; MEM32(cpu->esp) = 0x0F1A5EEDu;
            cpu->esp -= 4u; MEM32(cpu->esp) = s_one_mgr;   /* arg2 = the MANAGER (owner) */
            cpu->esp -= 4u; MEM32(cpu->esp) = s_one_flow;  /* arg1 = flow */
            fprintf(stderr, "[one#] CALL flow=0x%08x owner_mgr=0x%08x esp=0x%08x\n", s_one_flow, s_one_mgr, cpu->esp);
            fflush(stderr);
            x86_call(cpu, 0x0118f98au);
            fprintf(stderr, "[one#] RETURN eax=0x%08x\n", cpu->eax);
            fflush(stderr);
            cpu->esp = sv;
            s_one_busy = 0;
        }
    }
    if (s_ui_on && !s_ui_done && (unsigned long long)g_bs_tick_count >= 60ull) {
        s_ui_done = 1;
        ui_chain();
    }
    if (s_ns2_mgr == 0xFFFFFFFFu && !s_ns2_done && (unsigned long long)g_bs_tick_count >= 90ull) {
        s_ns2_done = 1;
        ns3_scan();
    }
    if (s_ns2_mgr && s_ns2_mgr != 0xFFFFFFFFu && !s_ns2_done && (unsigned long long)g_bs_tick_count >= 90ull) {
        s_ns2_done = 1;
        ns2_report("t90");
    }
    if (s_ns_on && !s_ns_done && (unsigned long long)g_bs_tick_count >= 60ull) {
        s_ns_done = 1;
        ns_report();
    }
    if (s_fo_on && !s_fo_done && (unsigned long long)g_bs_tick_count >= 5ull) {
        s_fo_done = 1;
        fo_scan();
    }
    if (s_ac_on) {
        const unsigned long long at60 = (unsigned long long)g_bs_tick_count;
        if (at60 == 60ull && !s_ac_done) { s_ac_done = 1; ac_report(); }
    }
    if (s_q_on) {
        const unsigned long long qt = (unsigned long long)g_bs_tick_count;
        if (qt == 1ull && !s_q_t1) { s_q_t1 = 1; q_sample("t1"); }
        else if (qt == 10ull && !s_q_t10) { s_q_t10 = 1; q_sample("t10"); }
        else if (qt == 60ull && !s_q_t60) { s_q_t60 = 1; q_sample("t60"); q_scan_managers(); }
    }
    if (s_vpclass_on) {
        const unsigned long long tk60 = (unsigned long long)g_bs_tick_count;
        if (tk60 == 60ull && !s_vp_got) { s_vp_got = 1; vp_report(); }
    }
    if (s_wvtick_on) {
        const unsigned long long wtk = (unsigned long long)g_bs_tick_count;
        if (wtk == 10ull && !s_wv_got10) { s_wv_got10 = 1; wv_snapshot(); }
        else if (wtk == 60ull && !s_wv_got60) { s_wv_got60 = 1; wv_compare(); }
    }
    if (s_gfx_on) {
        const unsigned long long tk = (unsigned long long)g_bs_tick_count;
        if (tk <= 60ull) pv_sample_views();
        if (tk == 1ull && !s_gfx_t1) { s_gfx_t1 = 1; gfx_control(); pv_report("t1"); }
        else if (tk == 10ull && !s_gfx_t10) { s_gfx_t10 = 1; gfx_control(); pv_report("t10"); }
        else if (tk == 60ull && !s_gfx_t60) { s_gfx_t60 = 1; gfx_control(); pv_report("t60"); }
    }
    if (s_ch_on && !s_fe_done2 && (unsigned long long)g_bs_tick_count >= 10ull) {
        s_fe_done2 = 1;
        fe_ladder2();
    }
}
static void sample_input(X86Cpu* cpu, uint32_t target_vma) {
    (void)target_vma;
    if (!s_ik_on || s_ik_done) return;
    const unsigned long long tick = (unsigned long long)g_bs_tick_count;
    if (tick < s_ik_tick) return;
    s_ik_done = 1;
    extern int pthread_main_np(void);
    if (!pthread_main_np()) {
        fprintf(stderr, "[ik#] skip tick=%llu: not the main thread\n", tick);
        fflush(stderr);
        return;
    }
    /* Resolve "Enter" from the runtime table. */
    char name[64];
    uint32_t enter_idx = 0u;
    for (uint32_t i = 1u; i <= 0x10000u; ++i) {
        if (!ik_name_string(i, name, sizeof(name))) continue;
        if (name[0] == 'E' && strcmp(name, "Enter") == 0) { enter_idx = i; break; }
    }
    if (!enter_idx) {
        fprintf(stderr, "[ik#] STOP tick=%llu: FName \"Enter\" not found in the name table"
                " (scanned 1..0x10000); no call made\n", tick);
        fflush(stderr);
        return;
    }
    /* Viewport client: client = MEM32(MEM32(0x1c543e0) + 0x2a4), the exact read
     * 0x00b01840 performs. Every hop guarded. */
    const uint32_t engine = gw2_word(0x1c543e0u);
    if (!engine || !mp_ok(engine, 0x2a8u)) {
        fprintf(stderr, "[ik#] STOP tick=%llu: engine 0x%08x unmapped\n", tick, engine);
        fflush(stderr);
        return;
    }
    const uint32_t client = gw2_word(engine + 0x2a4u);
    if (!client || !mp_ok(client, 4u)) {
        fprintf(stderr, "[ik#] STOP tick=%llu: client 0x%08x null/unmapped\n", tick, client);
        fflush(stderr);
        return;
    }
    const uint32_t vptr = gw2_word(client);
    if (!vptr || !mp_ok(vptr, 0x9cu)) {
        fprintf(stderr, "[ik#] STOP tick=%llu: vptr 0x%08x unmapped\n", tick, vptr);
        fflush(stderr);
        return;
    }
    const uint32_t fn = gw2_word(vptr + 0x98u);
    if (!fn || !mp_ok(fn, 4u)) {
        fprintf(stderr, "[ik#] STOP tick=%llu: slot +0x98 fn 0x%08x unusable\n", tick, fn);
        fflush(stderr);
        return;
    }
    /* The viewport the engine passes at 0x00c07944 is MEM32(MEM32(0x1a3d5a4)). */
    const uint32_t vp_holder = gw2_word(0x01a3d5a4u);
    const uint32_t viewport = (vp_holder && mp_ok(vp_holder, 4u)) ? gw2_word(vp_holder) : 0u;
    const uint32_t frame_esp = cpu->esp - 40u;
    if (frame_esp < 0x1000u || frame_esp > g_x86_arena.stack_top) {
        fprintf(stderr, "[ik#] STOP tick=%llu: scratch frame 0x%08x out of range\n", tick, frame_esp);
        fflush(stderr);
        return;
    }
    /* Log EVERY argument before the call, then flush. */
    fprintf(stderr,
            "[ik#] pre tick=%llu client=0x%08x vptr=0x%08x slot98=0x%08x (cdecl, no this)"
            " args=[viewport=0x%08x, FName={%u,0}] key=\"%s\" amount=1.0 frame=0x%08x\n",
            tick, client, vptr, fn, viewport, enter_idx, name, frame_esp);
    fflush(stderr);

    /* ARG LAYOUT VERIFIED FROM THE CALLEE, not from the marshaller. The resolved slot
     * 0x00fba0be is CDECL and takes no 'this':
     *   0x00fba0c4  mov eax,[ebp+0x8]                  <- arg0 (FViewport*)
     *   0x00fba0c7  movss xmm0,[ebp+0x14]              <- arg3 (float Amount)
     *   0x00fba0cc  ucomiss xmm0,[eax+0x88]            <- compares against viewport+0x88
     *   0x00fba0d5  lea ecx,[ebp+0xc] / movsd          <- arg1 (8-byte FName)
     * So: +0x8 FViewport*, +0xc FName{Index,Number}, +0x14 Amount, and no arg2.
     * (An earlier version passed the marshaller's __thiscall shape with ecx=client;
     *  that clobbered nothing but was the wrong contract for this slot.) */
    const X86Cpu saved = *cpu;
    MEM32(frame_esp)       = 0xdead0006u;  /* [esp] = return address (cdecl) */
    MEM32(frame_esp + 4u)  = viewport;     /* arg0: FViewport*            */
    MEM32(frame_esp + 8u)  = enter_idx;    /* arg1: FName.Index           */
    MEM32(frame_esp + 12u) = 0u;           /* arg1: FName.Number          */
    MEM32(frame_esp + 16u) = 0u;           /* unused (the callee reads +0x14) */
    MEM32(frame_esp + 20u) = 0x3f800000u;  /* arg3: FLOAT Amount = 1.0f   */
    cpu->esp = frame_esp;
    cpu->eip = 0u;
    const uint32_t ret = cpu->eax;         /* candidate: eax-at-return */
    *cpu = saved;
    fprintf(stderr, "[ik#] called=0x%08x tick=%llu ret=0x%08x(candidate) key=Enter idx=%u\n",
            fn, tick, ret, enter_idx);
    fflush(stderr);
}
static void sample_gw2(void) {
    const unsigned long tick = (unsigned long)g_bs_tick_count;
    const int which = tick >= 400ul ? 2 : tick >= 200ul ? 1 : tick >= 10ul ? 0 : -1;
    if (which < 0) return;
    if (__atomic_exchange_n(&s_gw2_flags[which], 1, __ATOMIC_ACQ_REL)) return;
    const uint32_t world = gw2_word(0x01c55b2cu);
    char map[64];
    uint32_t name_idx = 0u, name_entry = 0u;
    const int map_ok = world ? gw2_map_name(world, map, sizeof(map),
                                            &name_idx, &name_entry) : 0;
    fprintf(stderr,
            "[gw2#] tick=%lu gworld=0x%08x null=%d worldinfo=NA bBegunPlay=NA "
            "map=%s nameidx=%lu entry=0x%08x\n",
            tick, world, world ? 0 : 1, map_ok ? map : "NA",
            (unsigned long)name_idx, (unsigned int)name_entry);
    fflush(stderr);
}

/* ---- Task 4: BS_LOADPATH: the three proven lift stages, one SUMMARY ------- */
enum { BS_LP_N = 3, BS_LP_LOG = 5 };
static const uint32_t s_lp_addr[BS_LP_N] = {
    0x00b04b02u, /* Browse - UGameEngine vtable +0xf8 */
    0x00b07448u, /* LoadMap - UGameEngine vtable +0x100 */
    0x00b02678u  /* FURL wrapper - XEntry_P constructed at 0x00b02c95 */
};
static const char* const s_lp_name[BS_LP_N] = { "browse", "loadmap", "urlwrap" };
static volatile unsigned long long s_lp_n[BS_LP_N];
static volatile unsigned long long s_lp_first = 0ull, s_lp_last = 0ull;
static volatile int s_lp_alarm_checked = 0;
static struct sigaction s_lp_prev_alarm;
/* ret candidate = cpu->eax at the next x86_call from the same caller frame
 * (the eax_next idiom already used by the NOLIFT probe). */
static __thread int s_lp_pending[BS_LP_N] = { 0, 0, 0 };
static __thread uint32_t s_lp_pending_esp[BS_LP_N];
static __thread unsigned long long s_lp_pending_n[BS_LP_N];
static __thread unsigned long long s_lp_pending_tick[BS_LP_N];

static void bs_lp_alarm(int sig, siginfo_t* info, void* ctx) {
    char buf[256]; char* p = buf;
    p = bs_dlistpop_str(p, "[lp#] SUMMARY");
    for (int i = 0; i < BS_LP_N; ++i) {
        p = bs_dlistpop_str(p, " ");
        p = bs_dlistpop_str(p, s_lp_name[i]);
        p = bs_dlistpop_str(p, "=");
        p = bs_dlistpop_u64(p, __atomic_load_n(&s_lp_n[i], __ATOMIC_RELAXED));
    }
    p = bs_dlistpop_str(p, " first=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_lp_first, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " last=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_lp_last, __ATOMIC_RELAXED));
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
    if (s_lp_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_lp_prev_alarm.sa_sigaction) {
            s_lp_prev_alarm.sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (s_lp_prev_alarm.sa_handler == SIG_IGN) return;
    _exit(128 + sig);
}

static void bs_loadpath_install_alarm(void) {
    struct sigaction cur;
    if (sigaction(SIGALRM, NULL, &cur) == 0 &&
        (cur.sa_flags & SA_SIGINFO) && cur.sa_sigaction == bs_lp_alarm) return;
    struct sigaction sa; memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_lp_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_lp_prev_alarm);
}

static void sample_loadpath(X86Cpu* cpu, uint32_t target_vma) {
    if (!__atomic_load_n(&s_lp_alarm_checked, __ATOMIC_ACQUIRE)) {
        if (!__atomic_exchange_n(&s_lp_alarm_checked, 1, __ATOMIC_ACQ_REL))
            bs_loadpath_install_alarm();  /* main() replaced our constructor handler */
    }
    for (int i = 0; i < BS_LP_N; ++i) {
        if (!s_lp_pending[i] || cpu->esp < s_lp_pending_esp[i]) continue;
        const unsigned long long n = s_lp_pending_n[i];
        const unsigned long long tick = s_lp_pending_tick[i];
        const uint32_t ret = cpu->eax;
        s_lp_pending[i] = 0;
        if (n <= (unsigned long long)BS_LP_LOG)
            fprintf(stderr, "[lp#] stage=%s tick=%llu ret=0x%08x\n",
                    s_lp_name[i], tick, ret);
        fflush(stderr);
    }
    for (int i = 0; i < BS_LP_N; ++i) {
        if (target_vma != s_lp_addr[i]) continue;
        const unsigned long long n =
            __atomic_add_fetch(&s_lp_n[i], 1ull, __ATOMIC_RELAXED);
        const unsigned long long tick = (unsigned long long)g_bs_tick_count;
        unsigned long long first = __atomic_load_n(&s_lp_first, __ATOMIC_RELAXED);
        if (first == 0ull || tick < first)
            (void)__atomic_compare_exchange_n(&s_lp_first, &first, tick, 0,
                                              __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        unsigned long long last = __atomic_load_n(&s_lp_last, __ATOMIC_RELAXED);
        while (tick > last &&
               !__atomic_compare_exchange_n(&s_lp_last, &last, tick, 0,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
        if (n <= (unsigned long long)BS_LP_LOG && !s_lp_pending[i]) {
            s_lp_pending[i] = 1;
            s_lp_pending_n[i] = n;
            s_lp_pending_tick[i] = tick;
            s_lp_pending_esp[i] = cpu->esp;
        }
        return;
    }
}

/* Task 5: one-tick direct-callee census + boot-phase thunk return audit. Only
 * x86_call entries are visible; vtable-indirect calls (world tick +0x2c,
 * viewport tick +0x26/+0x40, travel +0x3f) are lowered as host indirect calls
 * and are NOT observable here - they are named in the report, not guessed.
 * Thunk returns: x86_call has no return hook, so a bridged stub's EAX is read
 * at the next x86_call from the same thread/caller frame; this is an
 * eax-at-next-call approximation and is called out as such in the report. */
enum { BS_TICKTRACE_MAX = 256, BS_THKZ_SLOTS = 64, BS_THKZ_LOG = 8,
       BS_ARM_EARLY_N = 4, BS_ARM_SITE_LOG = 8 };
static uint32_t s_ticktrace_vma[BS_TICKTRACE_MAX];
static int s_ticktrace_n = 0;
static volatile int s_ticktrace_emitted = 0;
/* The four callees on the early-return arm of UGameEngine::Tick (Ghidra
 * FUN_00b0f6ee): FUN_00b43746, FUN_007ff28e, FUN_00b02424, FUN_00b10750. */
static const uint32_t s_arm_early_addr[BS_ARM_EARLY_N] = {
    0x00b43746u, 0x007ff28eu, 0x00b02424u, 0x00b10750u
};
/* Pushed guest return addresses of the vtable-indirect calls inside Tick.
 * World +0x2c: 0x00b0f9d1; world +0x2d: 0x00b0fd04.
 * Viewport +0x26: 0x00b0fa19. target_vma is the computed indirect target. */
static volatile unsigned long long s_arm_early = 0ull;
static volatile unsigned long long s_arm_early_n[BS_ARM_EARLY_N];
static volatile unsigned long long s_arm_world_site = 0ull;
static volatile unsigned long long s_arm_viewport_site = 0ull;
static uint32_t s_arm_site_vma[6];
static unsigned long long s_arm_site_n[6];
static int s_arm_site_slots = 0;
static volatile int s_thz_alarm_checked = 0;
static struct sigaction s_thz_prev_alarm;
static uint32_t s_thz_target[BS_THKZ_SLOTS];
static unsigned long long s_thz_count[BS_THKZ_SLOTS];
static volatile int s_thz_slots = 0;
static volatile unsigned long long s_thz_hits = 0ull;
static __thread uint32_t s_thz_pending = 0u;
static __thread uint32_t s_thz_pending_esp = 0u;
static __thread unsigned long long s_thz_pending_tick = 0ull;

static void bs_thz_alarm(int sig, siginfo_t* info, void* ctx) {
    char buf[128]; char* p = buf;
    p = bs_dlistpop_str(p, "[thz#] SUMMARY targets=");
    p = bs_dlistpop_u64(p, (unsigned long long)__atomic_load_n(&s_thz_slots, __ATOMIC_RELAXED));
    p = bs_dlistpop_str(p, " hits=");
    p = bs_dlistpop_u64(p, __atomic_load_n(&s_thz_hits, __ATOMIC_RELAXED));
    *p++ = '\n';
    (void)!write(2, buf, (size_t)(p - buf));
    if (s_gate_on) {
        char gate_buf[192]; char* q = gate_buf;
        q = bs_dlistpop_str(q, "[gate#] SUMMARY calls=");
        q = bs_dlistpop_u64(q, __atomic_load_n(&s_gate_calls, __ATOMIC_RELAXED));
        q = bs_dlistpop_str(q, " ret1=");
        q = bs_dlistpop_u64(q, __atomic_load_n(&s_gate_ret1, __ATOMIC_RELAXED));
        q = bs_dlistpop_str(q, " ret0=");
        q = bs_dlistpop_u64(q, __atomic_load_n(&s_gate_ret0, __ATOMIC_RELAXED));
        q = bs_dlistpop_str(q, " tick_first=");
        q = bs_dlistpop_u64(q, __atomic_load_n(&s_gate_tick_first, __ATOMIC_RELAXED));
        q = bs_dlistpop_str(q, " tick_last=");
        q = bs_dlistpop_u64(q, __atomic_load_n(&s_gate_tick_last, __ATOMIC_RELAXED));
        *q++ = '\n';
        (void)!write(2, gate_buf, (size_t)(q - gate_buf));
    }
    if (s_eng_on) {
        char wt_buf[96]; char* w = wt_buf;
        w = bs_dlistpop_str(w, "[wt#] SUMMARY entries=");
        w = bs_dlistpop_u64(w, __atomic_load_n(&s_wt_entries, __ATOMIC_RELAXED));
        *w++ = '\n';
        (void)!write(2, wt_buf, (size_t)(w - wt_buf));
    }
    if (s_set3a7_on) {
        char g3_buf[160]; char* g = g3_buf;
        g = bs_dlistpop_str(g, "[g3#] SUMMARY writes=");
        g = bs_dlistpop_u64(g, __atomic_load_n(&s_g3_writes, __ATOMIC_RELAXED));
        g = bs_dlistpop_str(g, " f755=");
        g = bs_dlistpop_u64(g, __atomic_load_n(&s_g3_pre[0], __ATOMIC_RELAXED) +
                                __atomic_load_n(&s_g3_post[0], __ATOMIC_RELAXED));
        g = bs_dlistpop_str(g, " f773=");
        g = bs_dlistpop_u64(g, __atomic_load_n(&s_g3_pre[1], __ATOMIC_RELAXED) +
                                __atomic_load_n(&s_g3_post[1], __ATOMIC_RELAXED));
        g = bs_dlistpop_str(g, " f786=");
        g = bs_dlistpop_u64(g, __atomic_load_n(&s_g3_pre[2], __ATOMIC_RELAXED) +
                                __atomic_load_n(&s_g3_post[2], __ATOMIC_RELAXED));
        g = bs_dlistpop_str(g, " f78e=");
        g = bs_dlistpop_u64(g, __atomic_load_n(&s_g3_pre[3], __ATOMIC_RELAXED) +
                                __atomic_load_n(&s_g3_post[3], __ATOMIC_RELAXED));
        g = bs_dlistpop_str(g, " spawn=");
        g = bs_dlistpop_u64(g, __atomic_load_n(&s_g3_pulse_hits[4], __ATOMIC_RELAXED));
        *g++ = '\n';
        (void)!write(2, g3_buf, (size_t)(g - g3_buf));
    }
    if (s_fin_on) {
        /* The four gated calls, counted WITHOUT BS_SET3A7: sample_set3a7 owns both
         * the counters and the write, so enabling the pulse just to read them would
         * write the byte ourselves and defeat the point of this probe. */
        char fin_buf[200]; char* p = fin_buf;
        const unsigned long long pre4 = __atomic_load_n(&s_g3_pre[0], __ATOMIC_RELAXED) +
                                        __atomic_load_n(&s_g3_pre[1], __ATOMIC_RELAXED) +
                                        __atomic_load_n(&s_g3_pre[2], __ATOMIC_RELAXED) +
                                        __atomic_load_n(&s_g3_pre[3], __ATOMIC_RELAXED);
        const unsigned long long post4 = __atomic_load_n(&s_g3_post[0], __ATOMIC_RELAXED) +
                                         __atomic_load_n(&s_g3_post[1], __ATOMIC_RELAXED) +
                                         __atomic_load_n(&s_g3_post[2], __ATOMIC_RELAXED) +
                                         __atomic_load_n(&s_g3_post[3], __ATOMIC_RELAXED);
        const unsigned long long spawn4 = __atomic_load_n(&s_g3_pulse_hits[4], __ATOMIC_RELAXED);
        p = bs_dlistpop_str(p, "[fin#] SUMMARY wrote3a7=");
        p = bs_dlistpop_u64(p, __atomic_load_n(&s_g3_writes, __ATOMIC_RELAXED));
        p = bs_dlistpop_str(p, " counted=0(fin)= r15calls=");
        p = bs_dlistpop_u64(p, pre4 + post4);
        p = bs_dlistpop_str(p, " spawn_entries=");
        p = bs_dlistpop_u64(p, spawn4);
        p = bs_dlistpop_str(p, " states=");
        p = bs_dlistpop_u64(p, __atomic_load_n(&s_fin_calls, __ATOMIC_RELAXED));
        *p++ = '\n';
        (void)!write(2, fin_buf, (size_t)(p - fin_buf));
    }
    if (s_thz_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_thz_prev_alarm.sa_sigaction) {
            s_thz_prev_alarm.sa_sigaction(sig, info, ctx);
            return;
        }
    } else if (s_thz_prev_alarm.sa_handler == SIG_IGN) return;
    _exit(128 + sig);
}

static void bs_thz_install_alarm(void) {
    struct sigaction cur;
    if (sigaction(SIGALRM, NULL, &cur) == 0 &&
        (cur.sa_flags & SA_SIGINFO) && cur.sa_sigaction == bs_thz_alarm) return;
    struct sigaction sa; memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_thz_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_thz_prev_alarm);
}

static void bs_thz_note(uint32_t target, uint32_t ret, unsigned long long tick) {
    int slot = -1;
    for (int i = 0; i < BS_THKZ_SLOTS; ++i)
        if (s_thz_target[i] == target) { slot = i; break; }
    if (slot < 0) {
        int old = __atomic_load_n(&s_thz_slots, __ATOMIC_RELAXED);
        if (old >= BS_THKZ_SLOTS) return;
        if (!__atomic_compare_exchange_n(&s_thz_slots, &old, old + 1, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
        slot = old;
        s_thz_target[slot] = target;
    }
    const unsigned long long n = ++s_thz_count[slot];
    __atomic_fetch_add(&s_thz_hits, 1ull, __ATOMIC_RELAXED);
    if (n <= (unsigned long long)BS_THKZ_LOG)
        fprintf(stderr, "[thz#] target=0x%08x ret=0x%08x tick=%llu "
                "(candidate: eax at next call, not a callee return)\n",
                target, ret, tick);
    fflush(stderr);
}

/* Record the COMPUTED target of a vtable-indirect call inside UGameEngine::Tick.
 * The lifted shard lowers the indirect call as x86_call(cpu, cpu->eax) and
 * pushes the guest call-site return address at [esp], exactly like the Init
 * indirect edge (commit 7e9fba6). target_vma IS the computed target. */
static void bs_arm_site_note(uint32_t site, uint32_t target, unsigned long long tick) {
    int slot = -1;
    for (int i = 0; i < s_arm_site_slots; ++i)
        if (s_arm_site_vma[i] == target) { slot = i; break; }
    if (slot < 0) {
        if (s_arm_site_slots >= 6) return;
        slot = s_arm_site_slots++;
        s_arm_site_vma[slot] = target;
    }
    const unsigned long long n = ++s_arm_site_n[slot];
    if (n <= (unsigned long long)BS_ARM_SITE_LOG)
        fprintf(stderr, "[arm#] indirect site=0x%08x target=0x%08x tick=%llu\n",
                site, target, tick);
    fflush(stderr);
}

/* No requested Tick callee has a demangled C++ symbol in the shipped i386
 * nlist; emit '-' rather than inventing a name. The report maps addresses to
 * Ghidra FUN_ names and roles. */
static void sample_ticktrace(X86Cpu* cpu, uint32_t target_vma) {
    if (!__atomic_load_n(&s_thz_alarm_checked, __ATOMIC_ACQUIRE)) {
        if (!__atomic_exchange_n(&s_thz_alarm_checked, 1, __ATOMIC_ACQ_REL))
            bs_thz_install_alarm();  /* main() replaced the constructor handler */
    }
    const unsigned long long tick = (unsigned long long)g_bs_tick_count;

    if (s_thz_pending != 0u && tick <= 200ull && cpu->esp >= s_thz_pending_esp) {
        const uint32_t target = s_thz_pending;
        const uint32_t ret = cpu->eax;
        const unsigned long long hit_tick = s_thz_pending_tick;
        s_thz_pending = 0u;
        if (ret == 0u || (int32_t)ret < 0) bs_thz_note(target, ret, hit_tick);
    }

    if (tick == s_ticktrace_tick) {
        for (int i = 0; i < BS_ARM_EARLY_N; ++i)
            if (target_vma == s_arm_early_addr[i]) {
                __atomic_fetch_add(&s_arm_early_n[i], 1ull, __ATOMIC_RELAXED);
                __atomic_fetch_add(&s_arm_early, 1ull, __ATOMIC_RELAXED);
            }
        /* Indirect vtable calls are lowered as x86_call(cpu, cpu->eax) with the
         * guest return address pushed at [esp]. Identify them by that site. */
        if (mp_ok(cpu->esp, 4u)) {
            const uint32_t site = MEM32(cpu->esp);
            if (site == 0x00b0f9d1u || site == 0x00b0fd04u) {
                __atomic_fetch_add(&s_arm_world_site, 1ull, __ATOMIC_RELAXED);
                bs_arm_site_note(site, target_vma, tick);
            } else if (site == 0x00b0fa19u) {
                __atomic_fetch_add(&s_arm_viewport_site, 1ull, __ATOMIC_RELAXED);
                bs_arm_site_note(site, target_vma, tick);
            }
        }
        int seen = 0;
        for (int i = 0; i < s_ticktrace_n; ++i)
            if (s_ticktrace_vma[i] == target_vma) { seen = 1; break; }
        if (!seen && s_ticktrace_n < BS_TICKTRACE_MAX)
            s_ticktrace_vma[s_ticktrace_n++] = target_vma;
    } else if (tick > s_ticktrace_tick &&
               !__atomic_exchange_n(&s_ticktrace_emitted, 1, __ATOMIC_ACQ_REL)) {
        for (int i = 0; i < s_ticktrace_n; ++i)
            fprintf(stderr, "[tick#] callee=0x%08x name=-\n", s_ticktrace_vma[i]);
        fprintf(stderr, "[tick#] end count=%d\n", s_ticktrace_n);
        fprintf(stderr,
                "[arm#] early=%llu site_0x00b0f9d1=%llu site_0x00b0fa19=%llu tick=%llu\n",
                __atomic_load_n(&s_arm_early, __ATOMIC_RELAXED),
                __atomic_load_n(&s_arm_world_site, __ATOMIC_RELAXED),
                __atomic_load_n(&s_arm_viewport_site, __ATOMIC_RELAXED),
                s_ticktrace_tick);
        for (int i = 0; i < BS_ARM_EARLY_N; ++i) {
            const unsigned long long n =
                __atomic_load_n(&s_arm_early_n[i], __ATOMIC_RELAXED);
            if (n)
                fprintf(stderr, "[arm#] early_fn=0x%08x n=%llu tick=%llu\n",
                        s_arm_early_addr[i], n, s_ticktrace_tick);
        }
        fflush(stderr);
    }

    if (tick <= 200ull && target_vma >= 0x013ec000u && target_vma < 0x01406000u) {
        s_thz_pending = target_vma;
        s_thz_pending_esp = cpu->esp;
        s_thz_pending_tick = tick;
    }
}

/* Task 7: gate probe. The return value is unavailable at x86_call entry; it is
 * read as cpu->eax at the next x86_call from the same caller frame and is
 * explicitly labelled (candidate). WorldContext comes from the gate's first
 * stack argument; the 0x3a0..0x3b0 byte window is read with mp_ok. */
static unsigned long long s_gate_arm_early[BS_GATE_TICKS_MAX][BS_ARM_EARLY_N];
static unsigned long long s_gate_arm_world[BS_GATE_TICKS_MAX];
static unsigned long long s_gate_arm_viewport[BS_GATE_TICKS_MAX];
static int s_gate_arm_emitted[BS_GATE_TICKS_MAX];
static int s_gate_wctx_logged[BS_GATE_TICKS_MAX];
static int s_gate_ret_logged[BS_GATE_TICKS_MAX];

static int bs_gate_slot(unsigned long long tick) {
    for (int i = 0; i < s_gate_tick_n; ++i)
        if (tick == (unsigned long long)s_gate_tick[i]) return i;
    return -1;
}

static void sample_gate(X86Cpu* cpu, uint32_t target_vma) {
    const unsigned long long tick = (unsigned long long)g_bs_tick_count;

    if (s_gate_pending != 0u && cpu->esp >= s_gate_pending_esp) {
        const uint32_t ret = cpu->eax;
        const unsigned long long hit_tick = s_gate_pending_tick;
        s_gate_pending = 0u;
        if (ret == 1u) __atomic_fetch_add(&s_gate_ret1, 1ull, __ATOMIC_RELAXED);
        else if (ret == 0u) __atomic_fetch_add(&s_gate_ret0, 1ull, __ATOMIC_RELAXED);
        const int hit_slot = bs_gate_slot(hit_tick);
        if (hit_slot >= 0 && s_gate_ret_logged[hit_slot] < BS_GATE_LOG) {
            ++s_gate_ret_logged[hit_slot];
            fprintf(stderr,
                    "[gate#] call tick=%llu ret_candidate=0x%08x read_at_tick=%llu "
                    "(candidate: eax at next call, not a callee return)\n",
                    hit_tick, ret, tick);
            fflush(stderr);
        }
    }

    if (target_vma == 0x00b0c936u) {
        __atomic_fetch_add(&s_gate_calls, 1ull, __ATOMIC_RELAXED);
        unsigned long long first = __atomic_load_n(&s_gate_tick_first, __ATOMIC_RELAXED);
        if (first == 0ull || tick < first)
            (void)__atomic_compare_exchange_n(&s_gate_tick_first, &first, tick, 0,
                                              __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        unsigned long long last = __atomic_load_n(&s_gate_tick_last, __ATOMIC_RELAXED);
        while (tick > last &&
               !__atomic_compare_exchange_n(&s_gate_tick_last, &last, tick, 0,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
        const int slot = bs_gate_slot(tick);
        if (slot >= 0 && !s_gate_wctx_logged[slot]) {
            s_gate_wctx_logged[slot] = 1;
            const uint32_t wctx = mp_ok(cpu->esp + 4u, 4u) ? MEM32(cpu->esp + 4u) : 0u;
            char hex[80];
            if (mp_ok(wctx, 0x3b4u)) {
                size_t n = 0u;
                for (uint32_t a = 0x3a0u; a <= 0x3b0u; ++a)
                    n += (size_t)snprintf(hex + n, sizeof(hex) - n, "%02x ",
                                          (unsigned)MEM8(wctx + a));
                if (n) hex[n - 1u] = '\0';
            } else {
                snprintf(hex, sizeof(hex), "unreadable");
            }
            const uint32_t gate_global = mp_ok(0x01c55674u, 4u)
                                       ? MEM32(0x01c55674u) : 0xffffffffu;
            fprintf(stderr,
                    "[gate#] wctx=0x%08x bytes_0x3a0..0x3b0=%s "
                    "gate_global_0x01c55674=0x%08x tick=%llu\n",
                    wctx, hex, gate_global, tick);
            fflush(stderr);
        }
        s_gate_pending = 0x00b0c936u;
        s_gate_pending_esp = cpu->esp;
        s_gate_pending_tick = tick;
    }

    for (int i = 0; i < s_gate_tick_n; ++i) {
        const unsigned long long t = (unsigned long long)s_gate_tick[i];
        if (tick == t) {
            for (int j = 0; j < BS_ARM_EARLY_N; ++j)
                if (target_vma == s_arm_early_addr[j]) ++s_gate_arm_early[i][j];
            if (mp_ok(cpu->esp, 4u)) {
                const uint32_t site = MEM32(cpu->esp);
                if (site == 0x00b0f9d1u || site == 0x00b0fd04u) ++s_gate_arm_world[i];
                else if (site == 0x00b0fa19u) ++s_gate_arm_viewport[i];
            }
        } else if (tick > t && !s_gate_arm_emitted[i] &&
                   !(s_ticktrace_on && t == s_ticktrace_tick)) {
            s_gate_arm_emitted[i] = 1;
            fprintf(stderr,
                    "[arm#] early=%llu site_0x00b0f9d1=%llu site_0x00b0fa19=%llu tick=%llu\n",
                    s_gate_arm_world[i] + s_gate_arm_viewport[i] +
                        s_gate_arm_early[i][0] + s_gate_arm_early[i][1] +
                        s_gate_arm_early[i][2] + s_gate_arm_early[i][3],
                    s_gate_arm_world[i], s_gate_arm_viewport[i], t);
            for (int j = 0; j < BS_ARM_EARLY_N; ++j)
                if (s_gate_arm_early[i][j])
                    fprintf(stderr, "[arm#] early_fn=0x%08x n=%llu tick=%llu\n",
                            s_arm_early_addr[j], s_gate_arm_early[i][j], t);
            fflush(stderr);
        }
    }
}

/* Task 9: EBX in FUN_00b0f6ee is loaded from [ebp+8] at 0x00b0f724 (the
 * UGameEngine::Tick first argument) and forwarded as the first argument to
 * FUN_00b0c936 at 0x00b0f727, which is exactly the wctx read by Task 7.
 * The world-tick candidate is the indirect call at 0x00b0f9cf, whose pushed
 * guest return address is 0x00b0f9d1; target_vma is the computed target. */
static void sample_eng(X86Cpu* cpu, uint32_t target_vma) {
    const unsigned long long tick = (unsigned long long)g_bs_tick_count;

    if (mp_ok(cpu->esp, 4u) && MEM32(cpu->esp) == 0x00b0f9d1u) {
        __atomic_fetch_add(&s_wt_entries, 1ull, __ATOMIC_RELAXED);
        fprintf(stderr, "[wt#] site=0x00b0f9cf target=0x%08x tick=%llu\n",
                target_vma, tick);
        fflush(stderr);
    }

    if (target_vma == 0x00b0c936u) {
        int slot = -1;
        for (int i = 0; i < s_eng_tick_n; ++i)
            if (tick == (unsigned long long)s_eng_tick[i]) { slot = i; break; }
        if (slot >= 0 && !s_eng_logged[slot]) {
            s_eng_logged[slot] = 1;
            const uint32_t obj = mp_ok(cpu->esp + 4u, 4u) ? MEM32(cpu->esp + 4u) : 0u;
            uint32_t f1ac = 0u, f1bc = 0u, f300 = 0u;
            uint8_t f3a7 = 0u;
            if (mp_ok(obj, 0x3b4u)) {
                f1ac = gw2_word(obj + 0x1acu);
                f1bc = gw2_word(obj + 0x1bcu);
                f300 = gw2_word(obj + 0x300u);
                f3a7 = MEM8(obj + 0x3a7u);
            }
            char name1[64], name2[64];
            uint32_t dummy_idx = 0u, dummy_entry = 0u;
            name1[0] = name2[0] = '\0';
            if (f1ac) {
                const uint32_t inner = gw2_word(f1ac);
                if (inner && !gw2_map_name(inner, name1, sizeof(name1),
                                           &dummy_idx, &dummy_entry))
                    name1[0] = '\0';
            }
            if (f1bc) {
                const uint32_t inner = gw2_word(f1bc);
                if (inner && !gw2_map_name(inner, name2, sizeof(name2),
                                           &dummy_idx, &dummy_entry))
                    name2[0] = '\0';
            }
            fprintf(stderr,
                    "[eng#] tick=%llu obj=0x%08x f1ac=0x%08x f1bc=0x%08x "
                    "f300=0x%08x f3a7=0x%02x name_f1ac=%s name_f1bc=%s\n",
                    tick, obj, f1ac, f1bc, f300, (unsigned)f3a7,
                    name1[0] ? name1 : "null", name2[0] ? name2 : "null");
            fflush(stderr);
        }
    }
}

/* Task 16 / running-build Task 3: one-shot pulse only. No continuous mode.
 * The engine pointer is the gate/Tick first argument (EBX, 0x00b0f724). Count
 * the four early-arm call sites for the report; write +0x3a7 exactly once. */
static volatile uint32_t s_g3_engine = 0u;

static void sample_set3a7(X86Cpu* cpu, uint32_t target_vma) {
    const unsigned long long tick = (unsigned long long)g_bs_tick_count;

    if (mp_ok(cpu->esp, 4u)) {
        const uint32_t site = MEM32(cpu->esp);
        for (int i = 0; i < BS_G3_SITES; ++i) {
            if (site != s_g3_ret[i]) continue;
            if (!s_g3_target[i]) s_g3_target[i] = target_vma;
            if (tick == s_set3a7_tick) {
                const unsigned long long n =
                    __atomic_add_fetch(&s_g3_pulse_hits[i], 1ull, __ATOMIC_RELAXED);
                fprintf(stderr,
                        "[g3#] entries site=0x%08x target=0x%08x n=%llu tick=%llu\n",
                        s_g3_site[i], target_vma, n, tick);
                fflush(stderr);
            }
            if (s_set3a7_done)
                __atomic_fetch_add(&s_g3_post[i], 1ull, __ATOMIC_RELAXED);
            else
                __atomic_fetch_add(&s_g3_pre[i], 1ull, __ATOMIC_RELAXED);
            break;
        }
    }

    if (s_set3a7_done || tick < s_set3a7_tick) return;

    if (target_vma == 0x00b0c936u) {
        const uint32_t obj = mp_ok(cpu->esp + 4u, 4u) ? MEM32(cpu->esp + 4u) : 0u;
        if (obj && mp_ok(obj, 0x3a9u)) {
            const uint8_t was = MEM8(obj + 0x3a7u);
            __atomic_store_n(&s_g3_engine, obj, __ATOMIC_RELAXED);
            MEM8(obj + 0x3a7u) = 1u;   /* leave +0x3a6 and +0x3a8 untouched */
            const unsigned long long writes =
                __atomic_add_fetch(&s_g3_writes, 1ull, __ATOMIC_RELAXED);
            s_set3a7_done = 1;
            const uint8_t stock3a8 = MEM8(obj + 0x3a8u);   /* one read, two fields */
            /* GWorld state at the pulse tick. The cell is the proven global
             * 0x01c55b2c read by sample_gw2; gw2_word() is the same guarded
             * accessor (MEMPTR returns NULL for an unmapped page, so the read
             * is skipped rather than faulting). "unmapped" is printed as a
             * sentinel distinct from a real NULL pointer (gworld=0x00000000).
             * The map name is decoded HERE, at tick 1, by the same helper
             * sample_gw2 uses (gw2_map_name), so GWorld's identity at the
             * pulse tick is measured and not carried over from a later tick. */
            const int gw_mapped = mp_ok(0x01c55b2cu, 4u);
            const uint32_t gw_val = gw_mapped ? gw2_word(0x01c55b2cu) : 0u;
            char gw_map[64];
            uint32_t gw_idx = 0u, gw_entry = 0u;
            int gw_map_ok = 0;
            gw_map[0] = '\0';
            if (gw_mapped && gw_val)
                gw_map_ok = gw2_map_name(gw_val, gw_map, sizeof(gw_map),
                                         &gw_idx, &gw_entry);
            fprintf(stderr,
                    "[g3#] set tick=%llu obj=0x%08x was=0x%02x now=0x%02x writes=%llu "
                    "stock3a8=0x%02x stockbit=%u gworld=0x%08x gwmapped=%u "
                    "gworld_map=%s\n",
                    tick, obj, (unsigned)was, (unsigned)MEM8(obj + 0x3a7u), writes,
                    (unsigned)stock3a8, (unsigned)(stock3a8 & 1u),
                    gw_val, (unsigned)gw_mapped,
                    (!gw_mapped) ? "UNMAPPED"
                                 : (gw_val ? (gw_map_ok ? gw_map : "UNNAMED")
                                           : "NULL"));
            fflush(stderr);
        }
    }
}


/* BS_FLA3A7=1: read-only census of the four +0x3a7 finalisation wrappers plus a
 * UGameEngine+0x3a7 sample. Independent of BS_SET3A7/BS_FINALISE (those WRITE the
 * byte); this group never writes it and never calls a guest function.
 *
 * HOT PATH COST: one integer compare against four constants and an early return.
 * Nothing else runs unless the target is one of the four. Counters are plain
 * unsigned long bumped on a match - no atomics, no locks. A lost increment under
 * concurrent wrappers is accepted: this is a census, not a synchronisation point,
 * and the four counters are incremented from at most one guest context in practice.
 * BS_FLA3A7 deliberately does NOT set bs_diag_on: enabling this group must not
 * switch on any other group's work, or the run stops being the baseline it measures. */
enum { BS_F3_N = 4 };
static const uint32_t s_f3_addr[BS_F3_N] = {
    0x00ef3f9au,   /* execOnLoadGameRetry               */
    0x00ef3fe6u,   /* execOnLoadGameInvalid             */
    0x00ef3f4eu,   /* execOnLoadGameInvalidWithFallback */
    0x00ef3f02u    /* execOnAutoSaveGameRetry           */
};
static const char* const s_f3_name[BS_F3_N] = {
    "OnLoadGameRetry", "OnLoadGameInvalid", "OnLoadGameInvalidWithFallback", "OnAutoSaveGameRetry"
};
static unsigned long s_f3_hits[BS_F3_N];
static unsigned long s_f3_calls = 0ul;      /* total matched calls, any wrapper */
static uint32_t s_f3_engine = 0u;           /* validated UGameEngine*, else 0    */
static int s_f3_engine_checked = 0;
static char s_f3_rej_cls[64];                /* class that failed validation, once */

/* Resolve an object's class name. Returns 1 only when the class resolves AND the
 * object passes the mp_ok guard for the bytes this group will read. */
static int bs_f3_class_of(uint32_t obj, char* out, size_t cap) {
    out[0] = '\0';
    if (!obj || !mp_ok(obj + 0x3a9u, 1u)) return 0;
    const uint32_t cp = gw2_word(obj + 0x20u);
    if (!cp || !mp_ok(cp + 0x18u, 4u)) return 0;
    ac_name(cp, out, cap);
    return out[0] != '\0';
}

/* Sample is CALL-SAMPLED, not per-tick: there is no cheap per-tick hook this group
 * can share without joining another group's hot path. It fires on every 200th
 * matched wrapper call and says so in the line. */
static void bs_f3_sample(unsigned long n_calls, const char* why) {
    const uint32_t e = s_f3_engine;
    if (!e) {
        fprintf(stderr, "[f3a7#] sample n=%lu (%s) tick=%llu engine=absent flag=absent\n",
                n_calls, why, (unsigned long long)g_bs_tick_count);
        fflush(stderr);
        return;
    }
    const unsigned v = (unsigned)MEM8(e + 0x3a7u);
    const char* meaning = (v == 0u) ? "idle" : (v == 1u) ? "just-loaded" : (v == 2u) ? "transitioning" : "unknown";
    fprintf(stderr, "[f3a7#] sample n=%lu (%s) tick=%llu engine=0x%08x flag=%u(%s)\n",
            n_calls, why, (unsigned long long)g_bs_tick_count, e, v, meaning);
    fflush(stderr);
}

static void bs_f3_on_call(X86Cpu* cpu, uint32_t target_vma) {
    /* Lazy install: by the first call, main() has already installed on_crash, so our
     * handler chains in front of it and survives to the watchdog. */
    /* Re-chain defensively: other groups (thunk_bridge's bs_neg_ensure_alarm, and
     * several later-installed diag groups) replace SIGALRM lazily on their own first
     * use, so a single install is not enough. Re-arm only when the current handler is
     * not ours - cheap (one sigaction query) and only until it sticks. */
    if (s_f3_alarm_installed < 8) bs_f3_install_alarm();
    /* Hot path: four compares, then leave. Everything else is behind a match. */
    int i = -1;
    if (target_vma == s_f3_addr[0]) i = 0;
    else if (target_vma == s_f3_addr[1]) i = 1;
    else if (target_vma == s_f3_addr[2]) i = 2;
    else if (target_vma == s_f3_addr[3]) i = 3;
    else if (target_vma == 0x00b0f6eeu) {
        /* Engine capture, still off the common path: only UGameEngine::Tick pays
         * the validation cost, and only until one object passes. */
        if (s_f3_engine_checked) return;
        s_f3_engine_checked = 1;
        if (cpu->esp > g_x86_arena.stack_top) return;
        const uint32_t cand = MEM32(cpu->esp + 4u);
        char cn[64];
        if (!bs_f3_class_of(cand, cn, sizeof(cn))) { snprintf(s_f3_rej_cls, sizeof(s_f3_rej_cls), "unreadable"); return; }
        if (strcmp(cn, "UGameEngine") != 0) {
            /* Validate at CAPTURE, not at print time: keep absent and remember
             * the class we actually saw so the report can name it once. */
            snprintf(s_f3_rej_cls, sizeof(s_f3_rej_cls), "%s", cn);
            return;
        }
        s_f3_engine = cand;
        return;
    }
    else return;

    const unsigned long n = ++s_f3_hits[i];
    const unsigned long total = ++s_f3_calls;
    if (n <= 32ul) {
        const uint32_t caller = mp_ok(cpu->esp, 4u) ? MEM32(cpu->esp) : 0u;
        fprintf(stderr, "[f3a7#] hit name=%s n=%lu caller=0x%08x tick=%llu\n",
                s_f3_name[i], n, caller, (unsigned long long)g_bs_tick_count);
        fflush(stderr);
        return;
    }
    if ((total % 200ul) == 0ul) bs_f3_sample(total, "call-sampled");
}

static struct sigaction s_f3_prev_alarm;

/* Signal-safe: writes the four TOTALs, the engine line and a final sample, then
 * chains to whatever handler was installed before us (the trap handler). dprintf is
 * not async-signal-safe; the other groups in this file use fprintf the same way, and
 * this fires once, at the end of the run. */
static void bs_f3_alarm(int sig, siginfo_t* info, void* ctx) {
    bs_f3_report();
    if (s_f3_prev_alarm.sa_flags & SA_SIGINFO) {
        if (s_f3_prev_alarm.sa_sigaction) s_f3_prev_alarm.sa_sigaction(sig, info, ctx);
    } else if (s_f3_prev_alarm.sa_handler == SIG_DFL) {
        signal(sig, SIG_DFL); raise(sig);
    } else if (s_f3_prev_alarm.sa_handler != SIG_IGN && s_f3_prev_alarm.sa_handler) {
        s_f3_prev_alarm.sa_handler(sig);
    }
}

static void bs_f3_install_alarm(void) {
    struct sigaction cur;
    if (sigaction(SIGALRM, NULL, &cur) == 0 &&
        (cur.sa_flags & SA_SIGINFO) && cur.sa_sigaction == bs_f3_alarm) {
        s_f3_alarm_installed = 8;   /* already ours; stop re-checking */
        return;
    }
    if (s_f3_alarm_installed >= 8) return;
    s_f3_alarm_installed++;
    struct sigaction sa; memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = bs_f3_alarm;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, &s_f3_prev_alarm);
}

static void bs_f3_report(void) {
    for (int i = 0; i < BS_F3_N; ++i)
        fprintf(stderr, "[f3a7#] TOTAL name=%s n=%lu\n", s_f3_name[i], s_f3_hits[i]);
    fprintf(stderr, "[f3a7#] engine=");
    if (s_f3_engine) fprintf(stderr, "0x%08x\n", s_f3_engine);
    else fprintf(stderr, "absent (candidate class=\"%s\")\n",
                  s_f3_rej_cls[0] ? s_f3_rej_cls : "none-seen");
    bs_f3_sample(s_f3_calls, "final");
    fflush(stderr);
}

void bs_diag_on_call(X86Cpu* cpu, uint32_t target_vma) {
    if (s_f3_on) bs_f3_on_call(cpu, target_vma);
    if (s_fps_on) sample_fps(cpu, target_vma);
    if (s_gworld_on) sample_gw2();
    if (s_loadpath_on) { sample_loadpath(cpu, target_vma); sample_gw2(); }
    if (s_ticktrace_on) sample_ticktrace(cpu, target_vma);
    if (s_gate_on) sample_gate(cpu, target_vma);
    if (s_eng_on) sample_eng(cpu, target_vma);
    if (s_set3a7_on) sample_set3a7(cpu, target_vma);
    if (s_fin_on) sample_finalise(cpu, target_vma);
    if (s_wi_on) sample_worldinfo();
    if (s_ik_on) sample_input(cpu, target_vma);
    if (s_ul_on) sample_ulayout();
    if (s_ub_on) sample_ubegin(cpu, target_vma);
    if (s_ch_on) sample_chain(cpu, target_vma);
    if (s_gfx_on) gfx_argv_probe(cpu, target_vma);
    if (s_world_on) sample_world(target_vma);
    if (s_async_on) sample_async(target_vma);
    if (s_loadfail_on) sample_loadfail(target_vma);
    if (s_nolift_on) sample_nolift(cpu, target_vma);
    if (s_ind_on) { sample_ind(cpu, target_vma); sample_gw(); }
    if (s_loadui) sample_loadui(cpu, target_vma);
    if (s_keyinject_on) sample_keyinject(cpu, target_vma);
    if (s_loadmap_on || s_browse_on) {
        /* UGameEngine::Tick 0x00b0f6ee passes its this at [ebp+8]. */
        if (target_vma == 0x00b0f6eeu && cpu->esp <= g_x86_arena.stack_top) {
            const uint32_t engine = MEM32(cpu->esp + 4u);
            if (mp_ok(engine, 0x304u))
                __atomic_store_n(&s_lm_engine, engine, __ATOMIC_RELAXED);
        }
    }
    if (s_loadmap_on) {
        sample_loadmap(cpu);
        const uint64_t lm_follow = __atomic_load_n(&s_lm_follow_tick, __ATOMIC_RELAXED);
        if (lm_follow && g_bs_tick_count >= lm_follow &&
            !__atomic_exchange_n(&s_lm_follow_tick, 0, __ATOMIC_ACQ_REL))
            lm_log_world("follow");
    }
    if (s_browse_on) {
        sample_browse(cpu);
        /* Two independent later samples: call_tick+20 and call_tick+60.
         * +0x300 is the decisive signal that Browse created the pending level. */
        static const uint64_t br_follow_offsets[3] = { 20ull, 60ull, 180ull };
        const uint64_t br_call = __atomic_load_n(&s_br_call_tick, __ATOMIC_RELAXED);
        int br_n = __atomic_load_n(&s_br_later_n, __ATOMIC_RELAXED);
        if (br_call && br_n < 3 &&
            (uint64_t)g_bs_tick_count >= br_call + br_follow_offsets[br_n]) {
            if (__atomic_compare_exchange_n(&s_br_later_n, &br_n, br_n + 1, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
                br_log_world("later", 0u);
        }
    }
    if (s_openmap_on) sample_openmap(cpu);
    if (s_p1_en) {
        static const uint32_t k_p1_vma[11] = {
            0x00b42956u, 0x00c25642u, 0x00c248ccu, 0x00c24b0eu,
            0x00c25722u, 0x00c25b6eu, 0x00bd671cu, 0x00bdcd30u,
            0x00b02678u, 0x00b07448u, 0x008e42feu
        };
        static const char* const k_p1_name[11] = {
            "UWorld::Tick", "USeq::+a4", "USeq::+c4_BeginPlay", "USeq::+c8",
            "USeq::+a8_FindAct", "USeq::+bc", "00bd671c", "00bdcd30",
            "UGameEng::Init", "UGameEng::Browse", "008e42fe"
        };
        static volatile unsigned s_p1_cnt[11] = {0};
        static volatile unsigned s_p1_a4_logs = 0;
        static volatile int s_p1_dump_ticks = 0;
        for (int i = 0; i < 11; ++i) {
            if (target_vma == k_p1_vma[i]) {
                __atomic_fetch_add(&s_p1_cnt[i], 1u, __ATOMIC_RELAXED);
                if (target_vma == 0x00c25642u) {
                    const unsigned n = __atomic_fetch_add(&s_p1_a4_logs, 1u, __ATOMIC_RELAXED);
                    if (n < 8u) {
                        const uint32_t obj = mp_ok(cpu->esp + 4u, 4u) ? MEM32(cpu->esp + 4u) : 0u;
                        const uint32_t dt  = mp_ok(cpu->esp + 8u, 4u) ? MEM32(cpu->esp + 8u) : 0u;
                        const uint32_t ret = mp_ok(cpu->esp, 4u) ? MEM32(cpu->esp) : 0u;
                        const uint32_t e8  = (obj && mp_ok(obj + 0xe8u, 4u)) ? gw2_word(obj + 0xe8u) : 0u;
                        const uint32_t md0n = (obj && mp_ok(obj + 0xd4u, 4u)) ? gw2_word(obj + 0xd4u) : 0u;
                        char nm[64]; nm[0] = '\0';
                        if (obj) fo_name(obj, nm, sizeof(nm));
                        fprintf(stderr, "[p1#] +a4 call#%u obj=0x%08x \"%s\" e8=0x%02x md0_n=%u dt=0x%08x ret=0x%08x tick=%llu\n",
                                n, obj, nm, e8 & 0xffu, md0n, dt, ret, (unsigned long long)g_bs_tick_count);
                        fflush(stderr);
                    }
                }
                break;
            }
        }
        const unsigned long long bt = (unsigned long long)g_bs_tick_count;
        int want_bit = 0;
        if (bt >= 1ull && bt < 60ull) want_bit = 1;
        else if (bt >= 60ull) want_bit = 2;
        if (want_bit && ((__atomic_fetch_or(&s_p1_dump_ticks, want_bit, __ATOMIC_ACQ_REL) & want_bit) == 0)) {
            for (int i = 0; i < 11; ++i) {
                fprintf(stderr, "[p1#] tick=%llu cnt %-18s (0x%08x) = %u\n",
                        bt, k_p1_name[i], k_p1_vma[i], s_p1_cnt[i]);
            }
            if (want_bit == 2) {
                char cmd[128]; cmd[0] = '\0';
                for (int k = 0; k < 120; ++k) {
                    if (!mp_ok(0x01c18cd0u + (uint32_t)k * 4u, 4u)) break;
                    uint32_t c = gw2_word(0x01c18cd0u + (uint32_t)k * 4u);
                    if (!c) break;
                    cmd[k] = (c >= 32u && c < 127u) ? (char)c : '?';
                    cmd[k + 1] = '\0';
                }
                const uint32_t dmp_ptr = mp_ok(0x01a3d6ecu, 4u) ? gw2_word(0x01a3d6ecu) : 0u;
                const uint32_t dmp_str = (dmp_ptr && mp_ok(dmp_ptr, 8u)) ? gw2_word(dmp_ptr) : 0u;
                char dmp[64]; dmp[0] = '\0';
                if (dmp_str) {
                    for (int k = 0; k < 60; ++k) {
                        if (!mp_ok(dmp_str + (uint32_t)k * 4u, 4u)) break;
                        uint32_t c = gw2_word(dmp_str + (uint32_t)k * 4u);
                        if (!c) break;
                        dmp[k] = (c >= 32u && c < 127u) ? (char)c : '?';
                        dmp[k + 1] = '\0';
                    }
                }
                fprintf(stderr, "[p1#] appCmdLine=\"%s\" DefaultLocalMap=\"%s\"\n", cmd, dmp);
                const uint32_t gw = gw2_word(0x01c55b2cu);
                const uint32_t w3c = (gw && mp_ok(gw + 0x48u, 4u)) ? gw2_word(gw + 0x3cu) : 0u;
                const uint32_t w44 = (gw && mp_ok(gw + 0x48u, 4u)) ? gw2_word(gw + 0x44u) : 0u;
                const uint32_t w204 = (gw && mp_ok(gw + 0x208u, 4u)) ? gw2_word(gw + 0x204u) : 0u;
                fprintf(stderr, "[p1#] GWorld=0x%08x w+3c=0x%08x w+44=0x%08x w+204=0x%08x\n", gw, w3c, w44, w204);
                const uint32_t pl = w44 ? w44 : w3c;
                if (pl && mp_ok(pl + 0x94u, 4u)) {
                    const uint32_t gsd = gw2_word(pl + 0x8cu), gsn = gw2_word(pl + 0x90u), gsm = gw2_word(pl + 0x94u);
                    fprintf(stderr, "[p1#] Level(0x%08x)+8c GameSequences Data=0x%08x Num=%u Max=%u\n", pl, gsd, gsn, gsm);
                    for (uint32_t j = 0u; j < gsn && j < 16u && gsd && mp_ok(gsd + j * 4u, 4u); ++j) {
                        const uint32_t sq = gw2_word(gsd + j * 4u);
                        char sn[64]; sn[0] = '\0'; if (sq) fo_name(sq, sn, sizeof(sn));
                        const uint32_t e8 = (sq && mp_ok(sq + 0xe8u, 4u)) ? gw2_word(sq + 0xe8u) : 0u;
                        const uint32_t md0n = (sq && mp_ok(sq + 0xd4u, 4u)) ? gw2_word(sq + 0xd4u) : 0u;
                        fprintf(stderr, "[p1#]   GameSeq[%u]=0x%08x \"%s\" e8=0x%02x md0_n=%u\n", j, sq, sn, e8 & 0xffu, md0n);
                    }
                }
                lv2_probe();
                for (uint32_t a = 0x04000000u; a + 0xec < 0x1a000000u; a += 4u) {
                    if (!mp_ok(a + 0xec, 4u) || gw2_word(a) != 0x01b34858u) continue;
                    char on[64]; on[0] = '\0'; fo_name(a, on, sizeof(on));
                    if (strcmp(on, "Main_Sequence") != 0 && strcmp(on, "Menu") != 0) continue;
                    fprintf(stderr, "[p1#] Seq obj=0x%08x \"%s\" parent=0x%08x e8=0x%02x md0=(0x%08x,%u,%u) mdc=(0x%08x,%u,%u) m84=(0x%08x,%u)\n",
                            a, on, gw2_word(a + 0x2cu), gw2_word(a + 0xe8u) & 0xffu,
                            gw2_word(a + 0xd0u), gw2_word(a + 0xd4u), gw2_word(a + 0xd8u),
                            gw2_word(a + 0xdcu), gw2_word(a + 0xe0u), gw2_word(a + 0xe4u),
                            gw2_word(a + 0x84u), gw2_word(a + 0x88u));
                }
            }
            fflush(stderr);
        }
    }
    if (s_fm) sample_forcemenu_call(cpu);
    if (s_st_en) sample_startname_call(cpu);
    if (s_swap_enabled) sample_swapname(cpu, target_vma);
    if (s_pe_probe) { bs_pe_ensure_alarm(); sample_pe(cpu, target_vma); }
    if (s_menupro) sample_menupro(cpu, target_vma);
    if (s_menupro) sample_menulife(cpu, target_vma);
    if (s_menupro) sample_sf(cpu, target_vma);
    if (s_patch_e8) sample_patch_e8(cpu, target_vma);
    if (s_menuobj) sample_menuobj(cpu, target_vma);
    if (s_vpvt) sample_vpvt(cpu, target_vma);
    if (s_displaywalk) sample_displaywalk(cpu, target_vma);
    if (s_dlclass) sample_dlclass(cpu, target_vma);
    if (s_clipctor) sample_clipctor(cpu, target_vma);
    if (s_flowprobe) sample_flowprobe(cpu, target_vma);
    if (s_zeroprobe) sample_zeroprobe(cpu, target_vma);
    if (s_flowobj) sample_flowobj(cpu, target_vma);
    if (s_supplyflow) sample_supplyflow(cpu, target_vma);
    if (s_gameplayers) sample_gameplayers(cpu, target_vma);
    if (s_mgrscan) sample_mgrscan(cpu, target_vma);
    if (s_handdraw) sample_handdraw(cpu, target_vma);
    if (s_objvp) sample_objvp(cpu, target_vma);
    if (s_gendraw) sample_gendraw(cpu, target_vma);
    if (s_fxgate) sample_fxgate(cpu, target_vma);
    if (s_pgate) sample_pgate(cpu, target_vma);
    if (s_seqarr) sample_seqarr(cpu, target_vma);
    if (s_movielist) sample_movielist(cpu, target_vma);
    if (s_rhi3) sample_rhi3(cpu, target_vma);
    if (s_gldraw) sample_gldraw(cpu, target_vma);
    if (s_vbuf) sample_vbuf(cpu, target_vma);
    if (s_varray) sample_varray(cpu, target_vma);
    if (s_saveload_on) { sample_saveload(cpu, target_vma); sample_saveload_boot(cpu, target_vma); }
    if (s_gotoframe) sample_goto_frame(cpu, target_vma);
    if (s_moviedef) sample_moviedef(cpu, target_vma);
    if (s_displist) sample_displist(cpu, target_vma);
    if (s_render_probe) sample_render_probe(cpu, target_vma);
    if (s_glwho) sample_glwho(cpu, target_vma);
    if (s_drawflag || s_force_visible) sample_draw_flag(cpu, target_vma);
    if (s_drawcall) sample_draw_calls(cpu, target_vma);
    if (s_force_draw) sample_force_draw(cpu, target_vma);
    if (s_force_draw2) sample_force_draw2(cpu, target_vma);
    if (s_moviereg) sample_movie_registration(cpu, target_vma);
    if (s_drawgate) sample_draw_gate(cpu, target_vma);
    if (s_gfx_range) sample_gfx_range(cpu, target_vma);
    if (s_notify_enabled) sample_notify_injection(cpu, target_vma);
    if (s_gfx_life_probe) sample_gfx_lifecycle(cpu, target_vma);
    if (s_config_probe) sample_config_entries(cpu, target_vma);
    if (s_ui_probe) sample_ui_construction(cpu, target_vma);
    if (s_force_enabled) sample_force_close(cpu, target_vma);
    if (s_async_log) sample_dt_chain(cpu, target_vma);
    if (s_async_log) sample_tick_caller(cpu, target_vma);
    if (s_async_log) sample_gfx_delta(cpu, target_vma);
    if (s_async_log) sample_movie_start(cpu, target_vma);
    if (s_async_log) sample_delta_time_chain(cpu, target_vma);
    if (s_async_log) sample_loading_screen(cpu, target_vma);
    if (s_async_log) sample_loader_loop(cpu, target_vma);
    if (s_async_log) sample_internal_read_return(cpu, target_vma);
    if (s_async_log) sample_precache_predicate(cpu, target_vma);
    if (s_async_log) sample_precache_return(cpu, target_vma);
    if (s_async_log) sample_internal_read_entry(cpu, target_vma);
    if (s_async_log) sample_async_io_run(cpu, target_vma);
    if (s_async_log) sample_io_request_completion_issue(cpu, target_vma);
    if (s_async_log) sample_async_io_thread_shell(cpu, target_vma);
    if (s_async_log) sample_fence_handshake(cpu, target_vma);
}
