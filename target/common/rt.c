/* rt.c - see rt.h */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "rt.h"
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __QNX__
#include <sys/neutrino.h>
#include <sys/procmgr.h>
#endif

static uint32_t g_mask;

int bl_rt_fifo(const char *who, int prio, uint32_t cpu_mask)
{
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = prio;
    int r = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (r) fprintf(stderr, "%s: SCHED_FIFO %d refused (%s)\n", who, prio, strerror(r));
    if (cpu_mask) {
#ifdef __QNX__
        if (ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)cpu_mask) == -1)
            fprintf(stderr, "%s: runmask 0x%x refused (%s)\n", who, cpu_mask, strerror(errno));
        else g_mask = cpu_mask;
#elif defined(__linux__)
        cpu_set_t set; CPU_ZERO(&set);
        for (int i = 0; i < 32; i++) if (cpu_mask & (1u << i)) CPU_SET(i, &set);
        if (pthread_setaffinity_np(pthread_self(), sizeof set, &set) == 0) g_mask = cpu_mask;
#endif
    }
    return r;
}

int bl_rt_runmask(const char *who, uint32_t cpu_mask)
{
#ifdef __QNX__
    if (ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)cpu_mask) == -1) {
        fprintf(stderr, "%s: runmask 0x%x refused (%s)\n", who, cpu_mask, strerror(errno));
        return errno;
    }
    g_mask = cpu_mask;
#elif defined(__linux__)
    cpu_set_t set; CPU_ZERO(&set);
    for (int i = 0; i < 32; i++) if (cpu_mask & (1u << i)) CPU_SET(i, &set);
    if (pthread_setaffinity_np(pthread_self(), sizeof set, &set) == 0) g_mask = cpu_mask;
#else
    (void)who; (void)cpu_mask;
#endif
    return 0;
}

int bl_rt_sporadic(const char *who, int hi_prio, int low_prio, double budget_ms, double period_ms)
{
#if defined(__QNX__) && defined(SCHED_SPORADIC)
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = hi_prio;
    sp.sched_ss_low_priority = low_prio;
    sp.sched_ss_max_repl = 8;
    sp.sched_ss_repl_period.tv_sec = (time_t)(period_ms / 1000.0);
    sp.sched_ss_repl_period.tv_nsec = (long)((period_ms - (double)sp.sched_ss_repl_period.tv_sec * 1000.0) * 1e6);
    sp.sched_ss_init_budget.tv_sec = (time_t)(budget_ms / 1000.0);
    sp.sched_ss_init_budget.tv_nsec = (long)((budget_ms - (double)sp.sched_ss_init_budget.tv_sec * 1000.0) * 1e6);
    int r = pthread_setschedparam(pthread_self(), SCHED_SPORADIC, &sp);
    if (r) fprintf(stderr, "%s: SCHED_SPORADIC refused (%s)\n", who, strerror(r));
    return r;
#else
    (void)hi_prio; (void)low_prio; (void)budget_ms; (void)period_ms;
    fprintf(stderr, "%s: SCHED_SPORADIC not available on this OS; best effort\n", who);
    return ENOTSUP;
#endif
}

int bl_rt_hires_timers(const char *who, uint64_t tolerance_ns)
{
#ifdef __QNX__
    _Uint64t tol = tolerance_ns, old = 0;
    if (procmgr_timer_tolerance(0, &tol, &old) == -1) {
        fprintf(stderr, "%s: procmgr_timer_tolerance(%llu ns) failed (%s)\n",
                who, (unsigned long long)tolerance_ns, strerror(errno));
        return -1;
    }
    fprintf(stderr, "%s: timer tolerance %llu ns (was %llu ns) - high-resolution timers\n",
            who, (unsigned long long)tolerance_ns, (unsigned long long)old);
    return 0;
#else
    (void)who; (void)tolerance_ns;
    return 0;
#endif
}

int bl_rt_drop_privilege(const char *who)
{
#ifdef __QNX__
    const unsigned all = PROCMGR_ADN_ROOT | PROCMGR_ADN_NONROOT | PROCMGR_AOP_DENY | PROCMGR_AOP_LOCK;
    int r = procmgr_ability(0,
                            all | PROCMGR_AID_PRIORITY,
                            all | PROCMGR_AID_SPAWN,
                            all | PROCMGR_AID_FORK,
                            PROCMGR_AID_EOL);
    if (r != EOK) { fprintf(stderr, "%s: procmgr_ability failed (%s)\n", who, strerror(r)); return r; }
    fprintf(stderr, "%s: dropped and locked abilities: priority>63, spawn, fork\n", who);
    return 0;
#else
    (void)who;
    return 0;
#endif
}

int bl_rt_try_escalate(int prio)
{
    int pol; struct sched_param old, sp;
    pthread_getschedparam(pthread_self(), &pol, &old);
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = prio;
    int r = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (r == 0) pthread_setschedparam(pthread_self(), pol, &old);
    return r;
}

static double mono_now(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

int bl_tick_start(bl_tick_t *t, double period_s, int pulse_prio)
{
    memset(t, 0, sizeof *t);
    t->dt = period_s;
    t->t0 = mono_now() + period_s;
    /* Default on QNX: timer -> SIGEV_PULSE -> MsgReceivePulse. BALLAST_TICK=sleep selects
       absolute clock_nanosleep instead. A thread that receives a pulse runs at the pulse's
       priority, so the pulse carries the caller's own priority (pulse_prio <= 0) and the
       channel is fixed-priority: receiving the tick must never lower the control loop. */
    const char *mode = getenv("BALLAST_TICK");
    int want_pulse = !(mode && !strcmp(mode, "sleep"));
#ifdef __QNX__
    if (!want_pulse) return 0;
    if (pulse_prio <= 0) {
        struct sched_param sp; int pol;
        pulse_prio = (pthread_getschedparam(pthread_self(), &pol, &sp) == 0 && sp.sched_priority > 0)
                     ? sp.sched_priority : 10;
    }
#ifdef _NTO_CHF_FIXED_PRIORITY
    t->chid = ChannelCreate(_NTO_CHF_PRIVATE | _NTO_CHF_FIXED_PRIORITY);
#else
    t->chid = ChannelCreate(_NTO_CHF_PRIVATE);
#endif
    t->coid = (t->chid == -1) ? -1 : ConnectAttach(0, 0, t->chid, _NTO_SIDE_CHANNEL, 0);
    if (t->coid != -1) {
        struct sigevent ev;
        SIGEV_PULSE_INIT(&ev, t->coid, pulse_prio, _PULSE_CODE_MINAVAIL, 0);
        timer_t tid;
        if (timer_create(CLOCK_MONOTONIC, &ev, &tid) == 0) {
            struct itimerspec its;
            its.it_value.tv_sec = (time_t)t->t0;
            its.it_value.tv_nsec = (long)((t->t0 - (double)its.it_value.tv_sec) * 1e9);
            its.it_interval.tv_sec = (time_t)period_s;
            its.it_interval.tv_nsec = (long)((period_s - (double)its.it_interval.tv_sec) * 1e9);
            if (timer_settime(tid, TIMER_ABSTIME | TIMER_PRECISE, &its, NULL) == 0) {
                t->tid = (long)tid; t->pulse = 1;
                return 0;
            }
            perror("timer_settime(TIMER_PRECISE)");
        } else perror("timer_create");
    }
    fprintf(stderr, "bl_tick: pulse timer unavailable, falling back to clock_nanosleep\n");
#else
    (void)pulse_prio; (void)want_pulse;
#endif
    return 0;
}

double bl_tick_wait(bl_tick_t *t)
{
    double sched = t->t0 + (double)t->n * t->dt;
#ifdef __QNX__
    if (t->pulse) {
        struct _pulse p;
        while (MsgReceivePulse(t->chid, &p, sizeof p, NULL) == -1 && errno == EINTR) { }
    } else
#endif
    {
        struct timespec ts;
        ts.tv_sec = (time_t)sched;
        ts.tv_nsec = (long)((sched - (double)ts.tv_sec) * 1e9);
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) { }
    }
    /* resynchronise: if we woke more than one period late, those ticks are gone - count them
       as skipped and continue from the current one instead of replaying a backlog */
    double now = mono_now();
    uint64_t cur = (uint64_t)((now - t->t0) / t->dt);
    if (cur > t->n) {
        t->skipped += cur - t->n;
        t->n = cur;
        sched = t->t0 + (double)t->n * t->dt;
    }
    t->n++;
    return sched;
}

double bl_thread_cpu_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

void bl_rt_describe(char *buf, int n)
{
    int pol; struct sched_param sp;
    pthread_getschedparam(pthread_self(), &pol, &sp);
    const char *p = pol == SCHED_FIFO ? "FIFO" : pol == SCHED_RR ? "RR" :
#ifdef SCHED_SPORADIC
                    pol == SCHED_SPORADIC ? "SPORADIC" :
#endif
                    "OTHER";
    if (g_mask) snprintf(buf, (size_t)n, "%s %d cpumask 0x%x", p, sp.sched_priority, g_mask);
    else snprintf(buf, (size_t)n, "%s %d", p, sp.sched_priority);
}
