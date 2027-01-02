/**
 * test_stage_r10_arena_threads.c — Stage R10 Thread-Safe Arena + Float/Double Dispatch
 */
#include "x86_arena.h"
#include "recomp_runtime.h"
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>

static void* worker_alloc_free(void* arg) {
    int id = *(int*)arg;
    for (int i = 0; i < 200; i++) {
        uint32_t p = bs_arena_alloc(64);
        assert(p >= 0x04000010u);
        assert(bs_arena_alloc_size(p) >= 64u);
        MEM32(p) = (uint32_t)(id * 1000 + i);
        assert(MEM32(p) == (uint32_t)(id * 1000 + i));
        bs_arena_free(p);
    }
    return NULL;
}

static float sample_f32(uint32_t x) { return (float)x * 0.5f; }
static double sample_f64(uint32_t x) { return (double)x * 0.25; }

int main(void) {
    assert(bs_arena_init(0) == 0);

    /* 1. Multi-threaded alloc/free + free-list reuse */
    pthread_t th[4];
    int ids[4] = { 1, 2, 3, 4 };
    uint32_t top_before = g_x86_arena.heap_top;
    for (int i = 0; i < 4; i++) assert(pthread_create(&th[i], NULL, worker_alloc_free, &ids[i]) == 0);
    for (int i = 0; i < 4; i++) assert(pthread_join(th[i], NULL) == 0);
    uint32_t top_after = g_x86_arena.heap_top;
    assert(top_after - top_before <= 4096u); /* Free-list reused blocks across threads */

    /* 2. Float / Double AAPCS64 dispatch */
    recomp_register(0x00990001u, (void*)sample_f32);
    recomp_register(0x00990002u, (void*)sample_f64);
    assert(fabsf(recomp_call1_f32(0x00990001u, 5u) - 2.5f) < 1e-6f);
    assert(fabs(recomp_call1_f64(0x00990002u, 9u) - 2.25) < 1e-9);

    printf("[stage_r10_arena_threads] 4-thread arena free-list + f32/f64 dispatch OK (heap_delta=%u)\n",
           top_after - top_before);
    bs_arena_shutdown();
    return 0;
}
