/*
 * rt.h - real-time scheduling helpers.
 *
 * QNX OS 8.0 does not provide the adaptive partitioning scheduler (APS). Ballast isolates
 * its critical paths with the mechanisms QNX 8.0 does provide:
 *   - SCHED_FIFO priorities for the recorder capture and control loops,
 *   - CPU runmasks (ThreadCtl _NTO_TCTL_RUNMASK) to pin them to dedicated cores,
 *   - SCHED_SPORADIC budgets for best-effort work (the operator gateway), so it cannot
 *     consume more than its budget at its normal priority,
 *   - per-thread CPU-time clocks to measure execution time of each control tick.
 * On Linux (development builds) the same calls map to SCHED_FIFO / sched_setaffinity, or
 * degrade gracefully when not permitted.
 */
#ifndef BALLAST_RT_H
#define BALLAST_RT_H

#include <stdint.h>

/* SCHED_FIFO at prio, pinned to the CPUs in cpu_mask (0 = leave affinity alone).
 * Returns 0 on success, otherwise an errno value (already logged). */
int bl_rt_fifo(const char *who, int prio, uint32_t cpu_mask);

/* SCHED_SPORADIC: run at hi_prio for budget_ms out of every period_ms, at low_prio otherwise.
 * Linux fallback: SCHED_OTHER (no budget enforcement). */
int bl_rt_sporadic(const char *who, int hi_prio, int low_prio, double budget_ms, double period_ms);

/* QNX 8.0: make this process's timers high-resolution (not rounded to the 1 ms clock tick) by
 * setting its default timer tolerance below one tick (needs the HIGH_RESOLUTION_TIMER ability,
 * which root has). No-op elsewhere. Returns 0 on success. */
int bl_rt_hires_timers(const char *who, uint64_t tolerance_ns);

/* Periodic tick source for a control loop.
 * QNX: a CLOCK_MONOTONIC POSIX timer armed with TIMER_ABSTIME|TIMER_PRECISE that delivers a
 *      pulse (SIGEV_PULSE) to a private channel; the loop blocks in MsgReceivePulse().
 * Elsewhere: absolute clock_nanosleep. */
typedef struct {
    double t0, dt;       /* first tick time, period (s) */
    uint64_t n;          /* ticks consumed */
    int chid, coid;      /* QNX channel / connection */
    long tid;            /* QNX timer id */
    int pulse;           /* 1 if pulse-driven */
    uint64_t skipped;    /* ticks skipped after an overrun (resynchronised, counted as missed) */
} bl_tick_t;
/* pulse_prio > 0 selects the pulse-driven timer (QNX); 0 selects clock_nanosleep.
 * Environment BALLAST_TICK=pulse|sleep overrides. */
int    bl_tick_start(bl_tick_t *t, double period_s, int pulse_prio);
double bl_tick_wait(bl_tick_t *t);   /* blocks until the next tick; returns its scheduled time */

/* QNX: permanently drop this process's privileged abilities: priorities above the unprivileged
 * maximum (63), spawn, fork. Locked, so they cannot be regained. Returns 0 on success. */
int bl_rt_drop_privilege(const char *who);

/* Try to raise the calling thread to SCHED_FIFO prio (used to demonstrate that a dropped
 * process cannot escalate). Returns 0 if it succeeded, else the errno. Restores policy on success. */
int bl_rt_try_escalate(int prio);

/* Pin the calling thread to cpu_mask without changing its scheduling policy. */
int bl_rt_runmask(const char *who, uint32_t cpu_mask);

/* CPU time consumed by the calling thread, in seconds. */
double bl_thread_cpu_s(void);

/* Human-readable description of the calling thread's policy ("FIFO 30 cpu1" ...). */
void bl_rt_describe(char *buf, int n);

#endif
