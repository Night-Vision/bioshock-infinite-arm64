/**
 * thunk_bridge.h — Stage R3 Import Thunk Bridge (i386 VMAs -> ARM64 Shims)
 *
 * Registers BioShock3 __IMPORT thunk addresses (0x013ec... - 0x01404...) into
 * recomp_runtime and marshals 32-bit guest pointers/handles to 64-bit host APIs.
 */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void recomp_register_thunks(void);

/* 64-bit host pointer <-> 32-bit guest handle (0xF0000001+) */
uint32_t bs_handle_intern(void* host_ptr);
void     bs_handle_free(uint32_t guest_handle);
void*    bs_handle_get(uint32_t guest_handle);

/* Diagnostic counters for the loader's completion semaphore (printed at alarm). */
void bs_sem_stats(unsigned long* waits, unsigned long* signals, unsigned long* blocks);
int bs_sem_top(uint32_t* callers, unsigned long* tids, unsigned long* waits, unsigned long* sigs,
               uint32_t* sems, uint32_t* owners, int n);

#ifdef __cplusplus
}
#endif
