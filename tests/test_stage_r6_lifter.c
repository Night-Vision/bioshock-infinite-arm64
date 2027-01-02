/**
 * test_stage_r6_lifter.c — Stage R6 Sharded ThinLTO + VTable Dispatch Verification
 */
#include "x86_arena.h"
#include "recomp_runtime.h"
#include <assert.h>
#include <stdio.h>

extern void bs_recomp_register_shards(void);

int main(void) {
    assert(bs_arena_init(0) == 0);
    bs_recomp_register_shards();

    /* Verify sharded functions registered in recomp_runtime */
    assert(recomp_lookup(0x00011375u) != NULL);
    assert(recomp_lookup(0x0003f7f5u) != NULL);

    /* Simulate 32-bit guest C++ object -> vtable -> slot[0x10] = 0x0003f7f5u */
    uint32_t obj_vma    = bs_arena_alloc(16);
    uint32_t vtable_vma = bs_arena_alloc(32);
    MEM32(obj_vma)              = vtable_vma;
    MEM32(vtable_vma + 0x10u)   = 0x0003f7f5u;

    uint32_t fn_vma = MEM32(MEM32(obj_vma) + 0x10u);
    assert(fn_vma == 0x0003f7f5u);
    assert(recomp_call1(fn_vma, 0) == 1u);

    uint64_t t = 0;
    void (*fn_time)(uint64_t*) = (void (*)(uint64_t*))recomp_lookup(0x00011375u);
    assert(fn_time != NULL);
    fn_time(&t);
    assert(t > 0);

    printf("[stage_r6_lifter] Sharded ThinLTO + guest vtable dispatch OK (t=%llu)\n",
           (unsigned long long)t);
    bs_arena_shutdown();
    return 0;
}
