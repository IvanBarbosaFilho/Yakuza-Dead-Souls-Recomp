/* (Dead Souls, 2026-12-02) portable time, sleep and allocation for the game module's hand-written code: on Windows
 * the module has no clock_gettime / nanosleep / sched_yield / prctl / aligned_alloc / struct timespec (its header
 * shim and the engine's exports are all it gets). The engine implements these (runtime/spu/spu_njobs.c). */
#pragma once
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
unsigned long long ds_us_now(void);      /* monotonic microseconds */
void ds_yield(void);
void ds_sleep_us(unsigned us);
void ds_timer_slack_1us(void);           /* Linux: this thread's timer slack to 1 us; Windows: nothing */
#ifdef _WIN32
void* _aligned_malloc(size_t n, size_t align);
#define ds_aligned_alloc(align, n) _aligned_malloc((n), (align))
#else
#include <stdlib.h>   /* aligned_alloc (declared there: C++ must not redeclare it) */
#define ds_aligned_alloc(align, n) aligned_alloc((align), (n))
#endif
#ifdef __cplusplus
}
#endif
struct ds_ts { long long tv_sec; long tv_nsec; };
static inline void ds_mono(struct ds_ts* t) { const unsigned long long u = ds_us_now(); t->tv_sec = (long long)(u / 1000000ull); t->tv_nsec = (long)(u % 1000000ull) * 1000L; }
