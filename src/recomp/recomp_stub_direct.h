#pragma once
#include <stdint.h>

/* Direct-indexed L1-resident stub table covering the 3 Mach-O import stub clusters:
 *   A: [0x013ec800, 0x013ed000) -> 1024 slots (offset 0)
 *   B: [0x013ef400, 0x013f0600) -> 2304 slots (offset 1024)
 *   C: [0x01404b00, 0x01405100) ->  768 slots (offset 3328)
 * Total: 4096 slots (32 KiB pointer table). Excludes the [0x013f0600, 0x01404b00)
 * internal C++ weak/coalesced symbol range so x86_call dispatches those directly
 * via g_x86_table without touching x86_thunk_cdecl_dispatch or x86_call_slow. */
#define BS_STUB_DIRECT_CAP 4096u

static inline int bs_stub_direct_index(uint32_t vma) {
    if (vma & 1u) return -1;
    if ((vma - 0x013ef400u) < 0x00001200u) return (int)(1024u + ((vma - 0x013ef400u) >> 1));
    if ((vma - 0x01404b00u) < 0x00000600u) return (int)(3328u + ((vma - 0x01404b00u) >> 1));
    if ((vma - 0x013ec800u) < 0x00000800u) return (int)((vma - 0x013ec800u) >> 1);
    return -1;
}

extern void* g_recomp_stub_direct[BS_STUB_DIRECT_CAP];
