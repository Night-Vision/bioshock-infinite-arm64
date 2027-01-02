/* P7 Task 2 fixture — a DELIBERATELY CORRUPTED copy of the lifted body of
 * 0x01134ece (real body: src/recomp/x86_shards/x86_shard_1304.c:102).
 *
 * Exactly one edit versus the real body: the call target at the PlayFlow call
 * site is changed from 0x0118f98a to 0x0118f990 (a wrong guest address).
 * Everything else is byte-identical in text.
 *
 * Purpose: prove tools/lift_fidelity.py reports a MISMATCH on a body it should
 * reject, i.e. that its green result on the real shard is not vacuous.
 * Point it at this directory:  --shard-dir tests/fixtures
 * Not compiled; not registered in any CMake target. */

void x86_sub_01134ece(X86Cpu* cpu) {
    uint32_t tmp32 = 0; uint64_t tmp64 = 0; (void)tmp32; (void)tmp64;
    cpu->esp -= 4u;
    MEM32(cpu->esp) = (uint32_t)(cpu->ebp);
    cpu->ebp = (uint32_t)(cpu->esp);
    tmp64 = (uint64_t)(uint32_t)(cpu->esp) - ((uint64_t)(uint32_t)(0x8u));
    cpu->cf = ((uint64_t)(uint32_t)(cpu->esp) < ((uint64_t)(uint32_t)(0x8u))) ? 1u : 0u;
    cpu->of = ((((uint32_t)(cpu->esp) ^ (uint32_t)(0x8u)) & ((uint32_t)(cpu->esp) ^ (uint32_t)tmp64)) >> 31) & 1u;
    cpu->esp = (uint32_t)((uint32_t)(tmp64 & 0xffffffffu));
    cpu->zf = ((tmp64) & 0xffffffffu) == 0;
    cpu->sf = (((tmp64) & 0x80000000u) != 0);
    cpu->pf = (uint32_t)(__builtin_parity((uint32_t)((tmp64) & 0xffu)) == 0);
    cpu->eax = (uint32_t)(MEM32((uint32_t)(cpu->ebp + 0x00000008u)));
    MEM32((uint32_t)(cpu->esp + 0x00000004u)) = (uint32_t)(cpu->eax);
    cpu->eax = (uint32_t)(MEM32((uint32_t)(cpu->ebp + 0x0000000cu)));
    MEM32((uint32_t)(cpu->esp)) = (uint32_t)(cpu->eax);
    cpu->esp -= 4u;
    MEM32(cpu->esp) = 0x01134ee6u;
    x86_call(cpu, 0x0118f990u);   /* CORRUPTED: real body calls 0x0118f98a */
    tmp64 = (uint64_t)(uint32_t)(cpu->esp) + (uint64_t)(uint32_t)(0x8u);
    cpu->cf = (tmp64 >> 32) & 1u;
    cpu->of = (((~((uint32_t)(cpu->esp) ^ (uint32_t)(0x8u))) & ((uint32_t)(cpu->esp) ^ (uint32_t)tmp64)) >> 31) & 1u;
    cpu->esp = (uint32_t)((uint32_t)(tmp64 & 0xffffffffu));
    cpu->zf = ((tmp64) & 0xffffffffu) == 0;
    cpu->sf = (((tmp64) & 0x80000000u) != 0);
    cpu->pf = (uint32_t)(__builtin_parity((uint32_t)((tmp64) & 0xffu)) == 0);
    cpu->ebp = (uint32_t)(MEM32(cpu->esp));
    cpu->esp += 4u;
    cpu->esp += 4u;
    return;
}
