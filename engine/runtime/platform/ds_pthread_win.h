/* (Dead Souls, 2026-12-02) what win32_posix_min.h does not cover and the native job-chain runner
 * (spu_jobrec.c) / native job host (spu_njobs.c) use on Windows: condition variables, threads, posix_memalign.
 * Mutexes, clock_gettime, usleep and sched_yield come from win32_posix_min.h (its pthread_mutex_t holds an
 * SRW lock). Nothing on Linux: there the real pthread.h is used. */
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <malloc.h>
#include <stdlib.h>
#include <stdint.h>
#include <time.h>
#include <errno.h>
#include "win32_posix_min.h"
typedef CONDITION_VARIABLE pthread_cond_t;
typedef HANDLE pthread_t;
#define PTHREAD_COND_INITIALIZER CONDITION_VARIABLE_INIT
static inline int pthread_cond_wait(pthread_cond_t* c, pthread_mutex_t* m) { SleepConditionVariableSRW(c, (PSRWLOCK)&m->srw, INFINITE, 0); return 0; }
static inline int pthread_cond_signal(pthread_cond_t* c) { WakeConditionVariable(c); return 0; }
static inline int pthread_cond_broadcast(pthread_cond_t* c) { WakeAllConditionVariable(c); return 0; }
static inline int pthread_cond_timedwait(pthread_cond_t* c, pthread_mutex_t* m, const struct timespec* abs)
{   /* abs: CLOCK_REALTIME */
    struct timespec now; timespec_get(&now, TIME_UTC);
    long long ms = (long long)(abs->tv_sec - now.tv_sec) * 1000 + (abs->tv_nsec - now.tv_nsec) / 1000000;
    if (ms < 0) ms = 0;
    return SleepConditionVariableSRW(c, (PSRWLOCK)&m->srw, (DWORD)ms, 0) ? 0 : ETIMEDOUT;
}
typedef struct { void* (*fn)(void*); void* arg; } ds_pt_start;
static DWORD WINAPI ds_pt_tramp(LPVOID p) { ds_pt_start s = *(ds_pt_start*)p; free(p); s.fn(s.arg); return 0; }
static inline int pthread_create(pthread_t* t, const void* attr, void* (*fn)(void*), void* arg)
{
    (void)attr;
    ds_pt_start* s = (ds_pt_start*)malloc(sizeof *s); if (!s) return EAGAIN;
    s->fn = fn; s->arg = arg;
    HANDLE h = CreateThread(NULL, 0, ds_pt_tramp, s, 0, NULL);
    if (!h) { free(s); return EAGAIN; }
    *t = h; return 0;
}
static inline int pthread_detach(pthread_t t) { CloseHandle(t); return 0; }
#define pthread_self() ((pthread_t)(uintptr_t)GetCurrentThreadId())
#define pthread_equal(a, b) ((a) == (b))
#ifndef CLOCK_THREAD_CPUTIME_ID
#define CLOCK_THREAD_CPUTIME_ID CLOCK_MONOTONIC
#endif
/* posix_memalign -> _aligned_malloc: such a block is freed with ds_aligned_free */
static inline int posix_memalign(void** p, size_t align, size_t n) { *p = _aligned_malloc(n, align); return *p ? 0 : ENOMEM; }
#define ds_aligned_free(p) _aligned_free(p)
#else
#define ds_aligned_free(p) free(p)
#endif
