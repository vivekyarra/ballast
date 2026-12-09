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

/* CPU time consumed by the calling thread, in seconds. */
double bl_thread_cpu_s(void);

/* Human-readable description of the calling thread's policy ("FIFO 30 cpu1" ...). */
void bl_rt_describe(char *buf, int n);

#endif
