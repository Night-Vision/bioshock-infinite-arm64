/**
 * x86_arena.h — 32-bit Virtual Address Space & CPU Context for Static Recompilation
 *
 * Allows statically lifted i386 functions from BioShock3 (43.6 MB Mach-O i386)
 * to execute natively on ARM64 while preserving 32-bit pointer arithmetic,
 * Mach-O segment VMAs (0x00001000+), and thunk dispatch (0x013ec000+).
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct X86Arena {
    uint8_t* base;
    size_t   size;       /* e.g. 512 MB */
    uint32_t heap_top;   /* bump/free-list start above Mach-O segments */
    uint32_t stack_top;  /* emulated 32-bit stack */
} X86Arena;

typedef struct X86Cpu {
    uint32_t eax, ecx, edx, ebx;
    uint32_t esp, ebp, esi, edi;
    uint32_t eip;
    uint32_t cf, zf, sf, of, pf;  /* pf: ucomiss/comiss/jp - see docs/AGENTS.md §10 */
    uint32_t fpucw;                /* x87 control word (RC bits: fistp rounding) */
    double   st[8];
    int32_t  st_top;
    uint64_t xmm[8][2];
    uint32_t gs_base;
    uint64_t mm[8];                /* MMX 64-bit registers (Wwise PCM resampler) */
} X86Cpu;

extern X86Arena g_x86_arena;

int  bs_arena_init(size_t arena_bytes);
void bs_arena_shutdown(void);
uint32_t bs_arena_alloc(uint32_t bytes);
void     bs_arena_free(uint32_t guest_addr);
uint32_t bs_arena_alloc_size(uint32_t guest_addr);
void     bs_arena_stats(uint32_t* heap_top, uint32_t* free_head, uint32_t* free_count, uint32_t* free_bytes);

/* Stage R1: Load i386 Mach-O __TEXT/__DATA/__OBJC segments at original VMAs */
int  bs_arena_load_macho(const char* macho_path);
void bs_arena_tlv_range(uint32_t* lo, uint32_t* hi);

/* 32-bit guest address or 64-bit host pointer -> 64-bit host pointer */
static inline void* bs_arena_ptr(uintptr_t addr) {
    if (addr == 0) return NULL;
    if (addr >= 0x100000000ULL) return (void*)addr; /* 64-bit host stack/rodata/arena ptr */
    if ((size_t)addr >= g_x86_arena.size) return NULL;
    return (void*)(g_x86_arena.base + addr);
}

#define MEMPTR(addr) bs_arena_ptr((uint32_t)(addr))
#define MEM8(addr)   (*(volatile uint8_t*)(g_x86_arena.base + (uint32_t)(addr)))
#define MEM16(addr)  (*(volatile uint16_t*)(g_x86_arena.base + (uint32_t)(addr)))
#define MEM32(addr)  (*(volatile uint32_t*)(g_x86_arena.base + (uint32_t)(addr)))
#define MEM64(addr)  (*(volatile uint64_t*)(g_x86_arena.base + (uint32_t)(addr)))

#ifdef __cplusplus
}
#endif
