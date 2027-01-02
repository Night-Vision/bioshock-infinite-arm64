/**
 * test_stage_x86_lifter.c — True ESP-Stack Static Recompilation Verification
 *
 * Executes Capstone-lifted BioShock3 x86_sub_00052c11 (wcscpy_s) using X86Cpu
 * + emulated ESP stack in x86_arena -> x86_thunk_cdecl_dispatch -> _wcslcpy.
 */
#include "x86_arena.h"
#include "recomp_runtime.h"
#include "thunk_bridge.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

extern void bs_recomp_register_x86_shards(void);

int main(void) {
    assert(bs_arena_init(0) == 0);

    const char* home = getenv("HOME");
    assert(home != NULL);
    char bin_path[1024];
    snprintf(bin_path, sizeof(bin_path),
             "%s/Library/Application Support/Steam/steamapps/common/"
             "BioShock Infinite/BioShock3.app/Contents/MacOS/BioShock3", home);
    assert(bs_arena_load_macho(bin_path) == 0);

    recomp_register_thunks();
    bs_recomp_register_x86_shards();

    /* Verify lifted functions are registered in X86Cpu table */
    assert(x86_lookup(0x00052c11u) != NULL);
    assert(x86_lookup(0x0067caaau) != NULL);

    /* Set up X86Cpu with emulated 32-bit ESP stack in x86_arena */
    X86Cpu cpu = {0};
    cpu.esp = g_x86_arena.stack_top;

    uint32_t dst_vma = bs_arena_alloc(64);
    uint32_t src_vma = bs_arena_alloc(64);
    wcscpy((wchar_t*)bs_arena_ptr(src_vma), L"ColumbiaX86");

    /* Push cdecl args right-to-left: (dst, count_in_wchars, src) + fake ret addr */
    cpu.esp -= 4u; MEM32(cpu.esp) = src_vma;
    cpu.esp -= 4u; MEM32(cpu.esp) = 16u;
    cpu.esp -= 4u; MEM32(cpu.esp) = dst_vma;
    cpu.esp -= 4u; MEM32(cpu.esp) = 0xDEAD0001u;

    x86_call(&cpu, 0x00052c11u);
    assert(cpu.eax == 0u);
    assert(wcscmp((const wchar_t*)bs_arena_ptr(dst_vma), L"ColumbiaX86") == 0);

    printf("[stage_x86_lifter] Capstone i386 -> C (0x00052c11 + 0x0067caaa) ESP-stack execution OK\n");
    bs_arena_shutdown();
    return 0;
}
