/**
 * recomp_runtime.h — Ghidra C Types & Dispatch Table for Static Recompilation (Stage R2)
 */
#pragma once
#include "x86_arena.h"
#include "abi_compat.h"
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Ghidra decompiler primitive types ---- */
typedef uint8_t  undefined;
typedef uint8_t  undefined1;
typedef uint16_t undefined2;
typedef uint32_t undefined3;
typedef uint32_t undefined4;
typedef uint64_t undefined5;
typedef uint64_t undefined6;
typedef uint64_t undefined8;
typedef uint8_t  byte;
typedef uint16_t ushort;
typedef uint32_t uint;
typedef uint64_t ulonglong;
typedef int64_t  longlong;
typedef double   longdouble;
typedef uint32_t (*code)(void);

#define CONCAT44(hi, lo) (((uint64_t)(uint32_t)(hi) << 32) | (uint64_t)(uint32_t)(lo))
#define CONCAT22(hi, lo) (((uint32_t)(uint16_t)(hi) << 16) | (uint32_t)(uint16_t)(lo))
#define CONCAT31(hi, lo) (((uint32_t)(hi) << 8) | (uint32_t)(uint8_t)(lo))
#define SUB41(x, n)      ((uint8_t)(((uint32_t)(x)) >> ((n) * 8)))
#define SUB42(x, n)      ((uint16_t)(((uint32_t)(x)) >> ((n) * 8)))
#define ZEXT14(x)        ((uint32_t)(uint8_t)(x))
#define ZEXT24(x)        ((uint32_t)(uint16_t)(x))
#define SEXT14(x)        ((uint32_t)(int32_t)(int8_t)(x))
#define SEXT24(x)        ((uint32_t)(int32_t)(int16_t)(x))

/* ---- 32-bit guest / 64-bit host pointer-safe dispatch table ---- */
typedef uintptr_t (*RecompFn0)(void);
typedef uintptr_t (*RecompFn1)(uintptr_t);
typedef uintptr_t (*RecompFn2)(uintptr_t, uintptr_t);
typedef uintptr_t (*RecompFn3)(uintptr_t, uintptr_t, uintptr_t);
typedef uintptr_t (*RecompFn4)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
typedef uintptr_t (*RecompFn5)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
typedef uintptr_t (*RecompFn6)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);

void  recomp_register(uint32_t guest_addr, void* host_fn);
void* recomp_lookup(uint32_t guest_addr);

/* ---- True ESP-stack static recompilation dispatch (X86Cpu) ---- */
typedef void (*RecompX86Fn)(X86Cpu* cpu);
void        x86_register(uint32_t guest_addr, RecompX86Fn fn);
RecompX86Fn x86_lookup(uint32_t guest_addr);
void        x86_call(X86Cpu* cpu, uint32_t target_vma);
/* Atomic helpers for lock xadd / xchg / cmpxchg (Clang __atomic_* builtins) */
uint32_t    bs_atomic_xadd(uint32_t ea, uint32_t v);
uint32_t    bs_atomic_xchg(uint32_t ea, uint32_t v);
void        bs_atomic_cmpxchg(X86Cpu* cpu, uint32_t ea, uint32_t expected, uint32_t v);
void        bs_atomic_cmpxchg8b(X86Cpu* cpu, uint32_t ea);
int64_t     bs_x87_round(double v, uint32_t cw);
uint32_t    bs_x87_cw(uint32_t cw);
void        bs_set_mxcsr(uint32_t v);
uint32_t    bs_get_mxcsr(void);
void        bs_cpuid(X86Cpu* cpu);
void        x86_unimplemented(X86Cpu* cpu, uint32_t pc);
int         x86_thunk_cdecl_dispatch(X86Cpu* cpu, uint32_t stub_vma);

static inline uintptr_t recomp_call0(uint32_t addr) {
    RecompFn0 fn = (RecompFn0)recomp_lookup(addr);
    return fn ? fn() : 0;
}
static inline uintptr_t recomp_call1(uint32_t addr, uintptr_t a0) {
    RecompFn1 fn = (RecompFn1)recomp_lookup(addr);
    return fn ? fn(a0) : 0;
}
static inline uintptr_t recomp_call2(uint32_t addr, uintptr_t a0, uintptr_t a1) {
    RecompFn2 fn = (RecompFn2)recomp_lookup(addr);
    return fn ? fn(a0, a1) : 0;
}
static inline uintptr_t recomp_call3(uint32_t addr, uintptr_t a0, uintptr_t a1, uintptr_t a2) {
    RecompFn3 fn = (RecompFn3)recomp_lookup(addr);
    return fn ? fn(a0, a1, a2) : 0;
}
static inline uintptr_t recomp_call4(uint32_t addr, uintptr_t a0, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    RecompFn4 fn = (RecompFn4)recomp_lookup(addr);
    return fn ? fn(a0, a1, a2, a3) : 0;
}
static inline uintptr_t recomp_call5(uint32_t addr, uintptr_t a0, uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4) {
    RecompFn5 fn = (RecompFn5)recomp_lookup(addr);
    return fn ? fn(a0, a1, a2, a3, a4) : 0;
}
static inline uintptr_t recomp_call6(uint32_t addr, uintptr_t a0, uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4, uintptr_t a5) {
    RecompFn6 fn = (RecompFn6)recomp_lookup(addr);
    return fn ? fn(a0, a1, a2, a3, a4, a5) : 0;
}

typedef float  (*RecompFn0F32)(void);
typedef float  (*RecompFn1F32)(uint32_t);
typedef float  (*RecompFn2F32)(uint32_t, uint32_t);
typedef double (*RecompFn0F64)(void);
typedef double (*RecompFn1F64)(uint32_t);

static inline float recomp_call0_f32(uint32_t addr) {
    RecompFn0F32 fn = (RecompFn0F32)recomp_lookup(addr);
    return fn ? fn() : 0.0f;
}
static inline float recomp_call1_f32(uint32_t addr, uint32_t a0) {
    RecompFn1F32 fn = (RecompFn1F32)recomp_lookup(addr);
    return fn ? fn(a0) : 0.0f;
}
static inline float recomp_call2_f32(uint32_t addr, uint32_t a0, uint32_t a1) {
    RecompFn2F32 fn = (RecompFn2F32)recomp_lookup(addr);
    return fn ? fn(a0, a1) : 0.0f;
}
static inline double recomp_call0_f64(uint32_t addr) {
    RecompFn0F64 fn = (RecompFn0F64)recomp_lookup(addr);
    return fn ? fn() : 0.0;
}
static inline double recomp_call1_f64(uint32_t addr, uint32_t a0) {
    RecompFn1F64 fn = (RecompFn1F64)recomp_lookup(addr);
    return fn ? fn(a0) : 0.0;
}

#ifdef __cplusplus
}
#endif
