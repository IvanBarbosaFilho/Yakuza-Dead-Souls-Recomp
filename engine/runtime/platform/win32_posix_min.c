/*
 * win32_posix_min.c -- Win32 implementations behind win32_posix_min.h.
 * The whole file is empty off Windows.
 */
#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>   /* getenv, atoi: DS_IDLE_SLEEP */

/* The force-included header #defines these names; this file defines the
 * real functions, so drop the macros here. */
#undef clock_gettime
#undef nanosleep
#undef usleep
#undef sleep
#undef sched_yield

#include "win32_posix_min.h"

_Static_assert(sizeof(pthread_mutex_t) == sizeof(SRWLOCK), "pthread_mutex_t must overlay SRWLOCK");

static LARGE_INTEGER s_freq;

static uint64_t qpc_ns(void)
{
    LARGE_INTEGER c;
    if (!s_freq.QuadPart) QueryPerformanceFrequency(&s_freq);
    QueryPerformanceCounter(&c);
    /* split so count * 1e9 cannot overflow 64 bits */
    return (uint64_t)(c.QuadPart / s_freq.QuadPart) * 1000000000ull
         + (uint64_t)(c.QuadPart % s_freq.QuadPart) * 1000000000ull / (uint64_t)s_freq.QuadPart;
}

int ps3w_clock_gettime(ps3w_clockid_t id, struct timespec* ts)
{
    if (!ts) { errno = EINVAL; return -1; }
    if (id == CLOCK_MONOTONIC) {
        const uint64_t ns = qpc_ns();
        ts->tv_sec  = (time_t)(ns / 1000000000ull);
        ts->tv_nsec = (long)(ns % 1000000000ull);
        return 0;
    }
    if (id == CLOCK_REALTIME) {
        FILETIME ft;
        GetSystemTimePreciseAsFileTime(&ft);
        uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime; /* 100 ns since 1601 */
        t -= 116444736000000000ull;                                          /* -> since 1970 */
        ts->tv_sec  = (time_t)(t / 10000000ull);
        ts->tv_nsec = (long)((t % 10000000ull) * 100ull);
        return 0;
    }
    errno = EINVAL;
    return -1;
}

/* (Dead Souls, 2026-12-03) an idle thread's short sleeps, for real. A sleep below a millisecond spins on QPC
 * (below), so a thread that polls for work with 20 us sleeps -- the native gs task, the job-chain
 * interpreter at a JTS -- burns a whole core while it has nothing to do (3 cores at 100% in the field, the
 * fan never settles; on Linux nanosleep really sleeps). Here a thread whose sleeps have followed one another
 * (less than 50 us of work between them) for more than DS_IDLE_AFTER_US (2000) sleeps on a high-resolution
 * waitable timer instead (~0.5-1 ms): a thread that just worked still answers within microseconds, one idle
 * for 2 ms gives the core back. DS_IDLE_SLEEP=0: always spin (as before). Waits ns either way (spins when it
 * does not sleep); returns 1 when it slept. */
static __declspec(thread) uint64_t t_idle_last_end, t_idle_since;
static __declspec(thread) HANDLE t_idle_timer;
int ps3w_idle_sleep_ns(uint64_t ns)
{
    static int on = -1; static uint64_t after_ns;
    if (on < 0) {
        const char* e = getenv("DS_IDLE_SLEEP"); const char* a = getenv("DS_IDLE_AFTER_US");
        after_ns = (a && atoi(a) > 0 ? (uint64_t)atoi(a) : 2000ull) * 1000ull;
        on = !(e && *e == '0');
    }
    if (!on) { const uint64_t end = qpc_ns() + ns; while (qpc_ns() < end) SwitchToThread(); return 0; }
    const uint64_t now = qpc_ns();
    if (now - t_idle_last_end > 50000ull) t_idle_since = now;   /* worked since the last sleep: idle from now */
    int slept = 0;
    if (now - t_idle_since >= after_ns) {
        if (!t_idle_timer) t_idle_timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (t_idle_timer) {
            LARGE_INTEGER due; due.QuadPart = -(LONGLONG)(ns / 100ull ? ns / 100ull : 1);
            if (SetWaitableTimer(t_idle_timer, &due, 0, NULL, NULL, FALSE)) { WaitForSingleObject(t_idle_timer, INFINITE); slept = 1; }
        }
    }
    if (!slept) { const uint64_t end = now + ns; while (qpc_ns() < end) SwitchToThread(); }
    t_idle_last_end = qpc_ns();
    return slept;
}

/* Sleeps below a millisecond spin on QPC with SwitchToThread, like the
 * toolkit's own sys_timer_usleep Windows branch: Sleep() rounds up to the
 * scheduler quantum, which would turn a 3 us wait into ~1 ms. */
static void sleep_ns(uint64_t ns)
{
    if (ns >= 1000000ull) {
        HANDLE t = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!t) t = CreateWaitableTimerW(NULL, TRUE, NULL);
        if (t) {
            LARGE_INTEGER due;
            due.QuadPart = -(LONGLONG)(ns / 100ull);
            SetWaitableTimer(t, &due, 0, NULL, NULL, FALSE);
            WaitForSingleObject(t, INFINITE);
            CloseHandle(t);
            return;
        }
        Sleep((DWORD)(ns / 1000000ull));
        return;
    }
    ps3w_idle_sleep_ns(ns);
}

int ps3w_nanosleep(const struct timespec* req, struct timespec* rem)
{
    if (!req || req->tv_nsec < 0 || req->tv_nsec >= 1000000000L) { errno = EINVAL; return -1; }
    sleep_ns((uint64_t)req->tv_sec * 1000000000ull + (uint64_t)req->tv_nsec);
    if (rem) { rem->tv_sec = 0; rem->tv_nsec = 0; }
    return 0;
}

int ps3w_usleep(unsigned long long usec) { sleep_ns(usec * 1000ull); return 0; }
unsigned ps3w_sleep(unsigned sec) { sleep_ns((uint64_t)sec * 1000000000ull); return 0; }
int ps3w_sched_yield(void) { SwitchToThread(); return 0; }

int pthread_mutex_init(pthread_mutex_t* m, const pthread_mutexattr_t* a)
{
    (void)a;
    InitializeSRWLock((PSRWLOCK)m);
    return 0;
}
int pthread_mutex_destroy(pthread_mutex_t* m) { (void)m; return 0; }
int pthread_mutex_lock(pthread_mutex_t* m) { AcquireSRWLockExclusive((PSRWLOCK)m); return 0; }
int pthread_mutex_trylock(pthread_mutex_t* m) { return TryAcquireSRWLockExclusive((PSRWLOCK)m) ? 0 : EBUSY; }
int pthread_mutex_unlock(pthread_mutex_t* m) { ReleaseSRWLockExclusive((PSRWLOCK)m); return 0; }

static __declspec(thread) char s_dlerr[256];

void* dlopen(const char* file, int mode)
{
    (void)mode;
    HMODULE h = file ? LoadLibraryA(file) : GetModuleHandleA(NULL);
    if (!h)
        FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, GetLastError(),
                       0, s_dlerr, sizeof s_dlerr, NULL);
    return (void*)h;
}
void* dlsym(void* handle, const char* name)
{
    FARPROC f = GetProcAddress((HMODULE)handle, name);
    if (!f)
        FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, GetLastError(),
                       0, s_dlerr, sizeof s_dlerr, NULL);
    return (void*)(uintptr_t)f;
}
int dlclose(void* handle) { return FreeLibrary((HMODULE)handle) ? 0 : -1; }
char* dlerror(void) { return s_dlerr[0] ? s_dlerr : (char*)"unknown error"; }

#endif /* _WIN32 */
