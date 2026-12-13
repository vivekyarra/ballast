/*
 * ballast-ctl - oscillation detection, damping and ride-through supervision.
 *
 * Threads:
 *   fast  (SCHED_FIFO 90, CPU 2, 1 kHz): ESS damping, ride-through state machine, rack
 *                                 actuation (shared-memory data plane), deadline accounting.
 *   slow  (SCHED_FIFO 25, 1 Hz):  spectrum of facility power 0.1-20 Hz over 20 s,
 *                                 dominant mode + alarm. Kept out of the fast loop on purpose.
 *   cmd   (QNX only): control-plane server attached as "ballast-ctl". Clients MsgSend()
 *                     operator commands; QNX priority inheritance runs this thread at the
 *                     sender's priority, so a command from the best-effort gateway can never
 *                     preempt the fast loop. A _PULSE_CODE_DISCONNECT pulse tells the
 *                     controller the instant a client (e.g. the gateway) dies.
 */
#include "../common/ballast.h"
#include "../common/ctlmsg.h"
#include "../dsp/dsp.h"
#include "../common/rt.h"
#ifdef __QNX__
#include <errno.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#endif
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t g_run = 1;
static void on_sig(int s) { (void)s; g_run = 0; }
static bl_shm_t *S;

/* ---- tunables ---- */
#define OSC_ALARM_MW      6.0     /* dominant mode amplitude that raises the alarm */
#define OSC_CLEAR_MW      3.0
#define OSC_BAND_MAX_HZ   5.0
#define OSC_MIN_BIN       1       /* alarm search starts at 0.2 Hz (bin 1) */
#define FILLER_ACTIVE     0.55    /* power floor during idle phase when damping */
#define STAGGER_FRAC      0.6     /* fraction of the step period used to spread racks */
#define STEP_PERIOD_MS    1250.0  /* must match ops fleet period */
#define RT_V_LOW          0.90
#define RT_V_OK           0.93
#define RT_HOLD_MAX_S     0.50    /* ride-through envelope: hold racks on grid this long */
#define RT_STAGGER_DT_S   0.05    /* if the sag outlasts the envelope: one rack per 50 ms */
#define RT_RETURN_DT_S    0.25    /* recovery: one rack back per 250 ms */
#define RT_RETURN_WAIT_S  1.0
/* fast frequency response: proportional (droop) storage output outside a dead band, full
   FFR_MAX_MW at FFR_FULL_HZ from nominal. Storage only: the power floor is what damps the
   training oscillation, so it is kept, and FFR_MAX_MW leaves storage headroom for damping. */
#define FFR_DEADBAND_HZ   0.03
#define FFR_FULL_HZ       0.50
#define FFR_MAX_MW        30.0


/* ------------------------------------------------------------------ command server */
#ifdef __QNX__
static int validate_and_apply(const bl_ctlmsg_t *m)
{
    switch (m->kind) {
    case BL_CMD_NONE:                     /* connect handshake / ping */
        return EOK;
    case BL_CMD_SET_MODE:
        atomic_store(&S->mode, m->a > 0.5f ? BL_MODE_ACTIVE : BL_MODE_BYPASS);
        return EOK;
    case BL_CMD_INJECT_SAG:
        if (!(m->a >= 0.1f && m->a <= 0.95f && m->b >= 10.0f && m->b <= 5000.0f)) return EINVAL;
        break;
    case BL_CMD_INJECT_FREQ:
        if (!(m->a >= -1.0f && m->a <= 1.0f && m->b >= 10.0f && m->b <= 20000.0f)) return EINVAL;
        break;
    case BL_CMD_REPLAY:
        if (m->a > 0.5f && !(S->replay_n >= 2 && S->replay_n <= BL_REPLAY_MAX && S->replay_dt_s > 0)) return EINVAL;
        break;
    default:
        return EINVAL;
    }
    /* fault injections are forwarded to the plant model's mailbox */
    S->cmd_plant.kind = m->kind; S->cmd_plant.a = m->a; S->cmd_plant.b = m->b;
    atomic_fetch_add(&S->cmd_plant.seq, 1);
    return EOK;
}

static void *cmd_thread(void *arg)
{
    (void)arg;
    /* low base priority: while handling a message the thread inherits the sender's priority */
    bl_rt_fifo("ballast-ctl/cmd", 10, 0);
    name_attach_t *att = name_attach(NULL, BL_CTL_NAME, 0);
    if (!att) { perror("ballast-ctl: name_attach"); return NULL; }
    fprintf(stderr, "ballast-ctl: control plane attached as \"%s\" (MsgSend, priority inheritance)\n", BL_CTL_NAME);
    union { uint16_t type; struct _pulse pulse; bl_ctlmsg_t cmd; char raw[256]; } msg;
    int scoids[16]; int nsc = 0;                            /* connected client server-connections */
    while (g_run) {
        struct _msg_info info;
        int rcvid = MsgReceive(att->chid, &msg, sizeof msg, &info);
        if (rcvid == -1) continue;
        if (rcvid == 0) {                                   /* pulse */
            if (msg.pulse.code == _PULSE_CODE_DISCONNECT) {
                for (int i = 0; i < nsc; i++)
                    if (scoids[i] == msg.pulse.scoid) { scoids[i] = scoids[--nsc]; break; }
                ConnectDetach(msg.pulse.scoid);
                atomic_store(&S->ctl_clients, (uint32_t)nsc);
                atomic_fetch_add(&S->ctl_disconnects, 1);
                S->ctl_last_disconnect_s = bl_now_s();
                fprintf(stderr, "ballast-ctl: command client gone (disconnect pulse); control continues\n");
            }
            continue;
        }
        {   /* track clients by server connection id */
            int known = 0;
            for (int i = 0; i < nsc; i++) if (scoids[i] == info.scoid) { known = 1; break; }
            if (!known && nsc < 16) { scoids[nsc++] = info.scoid; atomic_store(&S->ctl_clients, (uint32_t)nsc); }
        }
        if (msg.type == _IO_CONNECT) {                      /* name_open() connect message */
            MsgReply(rcvid, EOK, NULL, 0);
            continue;
        }
        if (msg.type > _IO_BASE && msg.type <= _IO_MAX) { MsgError(rcvid, ENOSYS); continue; }
        if (msg.type != BL_CTLMSG_TYPE) { MsgError(rcvid, ENOSYS); continue; }
        int pol; struct sched_param sp;
        pthread_getschedparam(pthread_self(), &pol, &sp);   /* the inherited priority */
        bl_ctlreply_t r = { validate_and_apply(&msg.cmd), sp.sched_priority };
        S->ctl_last_cmd_prio = sp.sched_priority;
        atomic_fetch_add(&S->ctl_cmds, 1);
        MsgReply(rcvid, EOK, &r, sizeof r);
    }
    name_detach(att, 0);
    return NULL;
}
#endif

/* ------------------------------------------------------------------ slow thread */
static void *slow_thread(void *arg)
{
    (void)arg;
    bl_rt_fifo("ballast-ctl/analysis", 25, 0);
    static float win[BL_PWR_FS_HZ * 20];
    static float amp[200];
    const size_t n = sizeof win / sizeof win[0];
    int alarm = 0;
    double next = bl_now_s();
    while (g_run) {
        next += 1.0;
        bl_sleep_until(next);
        uint64_t ph = atomic_load_explicit(&S->p_head, memory_order_acquire);
        if (ph < n) continue;
        for (size_t i = 0; i < n; i++) win[i] = S->p_ring[(ph - n + i) % BL_PWR_RING];
        {   /* remove the linear trend: a load ramp or step (a fault, a frequency response) is not
               an oscillation, but without this it leaks into the lowest bins */
            double sx = 0, sy = 0, sxx = 0, sxy = 0;
            for (size_t i = 0; i < n; i++) { double x = (double)i; sx += x; sy += win[i]; sxx += x * x; sxy += x * win[i]; }
            double den = (double)n * sxx - sx * sx, b = den != 0 ? ((double)n * sxy - sx * sy) / den : 0, a = (sy - b * sx) / (double)n;
            for (size_t i = 0; i < n; i++) win[i] = (float)(win[i] - (a + b * (double)i));
        }
        bl_spec_bank(win, n, (double)BL_PWR_FS_HZ, 0.1, 0.1, 200, amp);
        int nb = (int)(OSC_BAND_MAX_HZ / 0.1);
        double fpk = 0, apk = 0;
        /* alarm search from 0.2 Hz: a 20 s window holds only two cycles of 0.1 Hz and cannot tell
           such a mode from a load step (the display still shows the 0.1 Hz bin) */
        bl_spec_peak(amp + OSC_MIN_BIN, nb - OSC_MIN_BIN, 0.1 + 0.1 * OSC_MIN_BIN, 0.1, &fpk, &apk);
        memcpy(S->spectrum, amp, sizeof amp);
        S->osc_hz = (float)fpk;
        S->osc_amp_mw = (float)apk;
        if (!alarm && apk > OSC_ALARM_MW) alarm = 1;
        else if (alarm && apk < OSC_CLEAR_MW) alarm = 0;
        atomic_store(&S->osc_alarm, (uint32_t)alarm);
        atomic_fetch_add(&S->spectrum_seq, 1);
    }
    return NULL;
}

/* ------------------------------------------------------------------ fast loop */
int main(void)
{
    signal(SIGINT, on_sig); signal(SIGTERM, on_sig);
    S = bl_shm_open(0);
    if (!S) return 1;
    S->pid_ctl = getpid();

    bl_rt_hires_timers("ballast-ctl", 10000);       /* process-wide, before threads start */
    pthread_t th;
    pthread_create(&th, NULL, slow_thread, NULL);
#ifdef __QNX__
    pthread_t cth;
    pthread_create(&cth, NULL, cmd_thread, NULL);
#endif
    bl_rt_fifo("ballast-ctl/fast", 90, 0x4);       /* CPU 2 */
    bl_rt_describe(S->sched_desc[2], sizeof S->sched_desc[2]);
    double wcet = 0, exec_acc = 0; int exec_n = 0;

    const double dt = 1.0 / BL_CTL_HZ;
    double p_lp = -1.0;                 /* slow mean of grid draw (for ESS high-pass) */
    double filler = 0.0;                /* ramped power floor */
    double stagger = 0.0;               /* ramped stagger fraction */
    uint32_t last_cmd = 0;
    uint32_t prev_mode = BL_MODE_BYPASS;

    /* ride-through state */
    bl_rt_t rt = BL_RT_NORMAL;
    double rt_t0 = 0, rt_next = 0;
    int    rt_ok_since_valid = 0;

    bl_tick_t tick;
    bl_tick_start(&tick, dt, 0);                    /* QNX: timer pulse at this thread's priority; BALLAST_TICK=sleep for clock_nanosleep */
    uint64_t skipped_seen = 0;
    fprintf(stderr, "ballast-ctl: running (%u Hz, %s)\n", BL_CTL_HZ,
            tick.pulse ? "pulse-driven precise timer" : "clock_nanosleep");

    while (g_run) {
        double next = bl_tick_wait(&tick);         /* scheduled time of this tick */
        double now = bl_now_s();
        if (tick.skipped != skipped_seen) {        /* ticks lost to a stall: missed deadlines */
            atomic_fetch_add(&S->ctl_missed, tick.skipped - skipped_seen);
            atomic_fetch_add(&S->ctl_ticks, tick.skipped - skipped_seen);
            skipped_seen = tick.skipped;
        }
        double cpu0 = bl_thread_cpu_s();
        {   /* wake-up lateness relative to the scheduled tick */
            double late_us = (now - next) * 1e6;
            int b = late_us < 50 ? 0 : late_us < 100 ? 1 : late_us < 250 ? 2 : late_us < 500 ? 3 :
                    late_us < 1000 ? 4 : late_us < 5000 ? 5 : 6;
            atomic_fetch_add_explicit(&S->ctl_late_hist[b], 1, memory_order_relaxed);
        }

        /* commands */
        uint32_t cs = atomic_load(&S->cmd_ctl.seq);
        if (cs != last_cmd) {
            last_cmd = cs;
            if (S->cmd_ctl.kind == BL_CMD_SET_MODE)
                atomic_store(&S->mode, S->cmd_ctl.a > 0.5f ? BL_MODE_ACTIVE : BL_MODE_BYPASS);
        }
        uint32_t mode = atomic_load(&S->mode);
        uint32_t nr = atomic_load(&S->n_racks);
        if (nr > BL_MAX_RACKS) nr = BL_MAX_RACKS;

        /* latest sample */
        uint64_t wh = atomic_load_explicit(&S->w_head, memory_order_acquire);
        if (wh == 0) { atomic_fetch_add(&S->ctl_ticks, 1); continue; }
        const bl_sample_t *sm = &S->ring[(wh - 1) % BL_RING_SAMPLES];
        double p = sm->p_mw, v = sm->v_pu;

        if (mode != prev_mode) {
            if (mode == BL_MODE_ACTIVE) {
                /* take ownership: bring any rack back that the native UPS logic dropped */
                rt = BL_RT_RECOVER; rt_next = now; rt_ok_since_valid = 0;
            }
            prev_mode = mode;
        }

        if (mode == BL_MODE_ACTIVE) {
            /* ---- 1. ESS damping: absorb deviation around the slow mean ---- */
            if (p_lp < 0) p_lp = p;
            p_lp += (p + S->ess_mw - p_lp) * (dt / 8.0);      /* mean of facility demand */
            double demand = p + S->ess_mw;                     /* what racks+cooling draw */
            double ess = demand - p_lp;                        /* discharge on peaks */
            /* ---- 2. power floor + stagger, ramped (no step changes for the grid) ---- */
            double want_f = atomic_load(&S->osc_alarm) || S->osc_amp_mw > OSC_CLEAR_MW ? FILLER_ACTIVE : FILLER_ACTIVE * 0.6;
            filler += (want_f - filler) * (dt / 2.0);
            stagger += (STAGGER_FRAC - stagger) * (dt / 2.0);

            /* ---- 3. ride-through supervisor ---- */
            switch (rt) {
            case BL_RT_NORMAL:
                if (v < RT_V_LOW) { rt = BL_RT_HOLD; rt_t0 = now; }
                break;
            case BL_RT_HOLD:
                ess = BL_ESS_MAX_MW;                           /* support during the sag */
                if (v >= RT_V_OK) { rt = BL_RT_NORMAL; }
                else if (now - rt_t0 > RT_HOLD_MAX_S) { rt = BL_RT_STAGGER; rt_next = now; }
                break;
            case BL_RT_STAGGER:
                ess = BL_ESS_MAX_MW;
                if (now >= rt_next) {                          /* one rack to UPS per step */
                    for (uint32_t i = 0; i < nr; i++)
                        if (atomic_load(&S->racks[i].online) && !atomic_load(&S->racks[i].on_ups)) {
                            atomic_store(&S->racks[i].on_ups, 1); break;
                        }
                    rt_next = now + RT_STAGGER_DT_S;
                }
                if (v >= RT_V_OK) { rt = BL_RT_RECOVER; rt_ok_since_valid = 0; }
                break;
            case BL_RT_RECOVER:
                if (v < RT_V_LOW) { rt = BL_RT_HOLD; rt_t0 = now; break; }
                if (!rt_ok_since_valid) { rt_ok_since_valid = 1; rt_next = now + RT_RETURN_WAIT_S; }
                if (now >= rt_next) {
                    int any = 0;
                    for (uint32_t i = 0; i < nr; i++)
                        if (atomic_load(&S->racks[i].on_ups)) {
                            atomic_store(&S->racks[i].on_ups, 0); any = 1; break;
                        }
                    rt_next = now + RT_RETURN_DT_S;
                    if (!any) rt = BL_RT_NORMAL;
                }
                break;
            }
            /* ---- 4. fast frequency response (under-frequency: discharge; over-frequency: charge) ---- */
            {
                double dev = BL_F_NOM_HZ - (double)sm->f_hz, x = 0.0;   /* + when frequency is low */
                if (dev > FFR_DEADBAND_HZ) x = (dev - FFR_DEADBAND_HZ) / (FFR_FULL_HZ - FFR_DEADBAND_HZ);
                else if (dev < -FFR_DEADBAND_HZ) x = (dev + FFR_DEADBAND_HZ) / (FFR_FULL_HZ - FFR_DEADBAND_HZ);
                if (x > 1.0) x = 1.0;
                if (x < -1.0) x = -1.0;
                double ffr = x * FFR_MAX_MW;
                ess += ffr;
                S->ffr_mw = (float)ffr;
            }
            if (ess > BL_ESS_MAX_MW) ess = BL_ESS_MAX_MW;
            if (ess < -BL_ESS_MAX_MW) ess = -BL_ESS_MAX_MW;
            S->ess_cmd_mw = (float)ess;
        } else {
            p_lp = -1.0; filler = 0.0; stagger = 0.0;
            rt = BL_RT_NORMAL;
            S->ess_cmd_mw = 0.0f; S->ffr_mw = 0.0f;
        }
        atomic_store(&S->rt_state, (uint32_t)rt);

        /* ---- rack actuation (ops forwards to phones, GPUs and virtual racks) ---- */
        uint32_t k = 0;
        for (uint32_t i = 0; i < nr; i++) {
            bl_rack_t *r = &S->racks[i];
            if (!atomic_load(&r->online)) continue;
            r->filler_cmd = (float)filler;
            r->offset_ms_cmd = (float)(stagger * STEP_PERIOD_MS * (double)k / (double)(nr ? nr : 1));
            k++;
        }

        /* ---- execution time (thread CPU clock) and deadline accounting ---- */
        double ex = bl_thread_cpu_s() - cpu0;
        if (ex > wcet) { wcet = ex; S->ctl_wcet_us = (float)(wcet * 1e6); }
        exec_acc += ex;
        if (++exec_n == 1000) { S->ctl_exec_us = (float)(exec_acc / exec_n * 1e6); exec_acc = 0; exec_n = 0; }
        atomic_fetch_add(&S->ctl_ticks, 1);
        if (bl_now_s() > next + dt) atomic_fetch_add(&S->ctl_missed, 1);
    }
    pthread_join(th, NULL);
    bl_shm_close(S);
    return 0;
}
