/*
 * ballast-plant - real-time grid + AI facility model (hardware-in-the-loop).
 *
 * Produces 4800 samples/s of 3-phase PCC voltage/current into the shared ring.
 * Facility load = racks (activity from phones, GPUs and virtual racks) + cooling - ESS.
 * Grid: Thevenin voltage drop, plus a lightly damped 0.8 Hz inter-area mode that a
 * synchronized training cadence can excite (forced oscillation), plus injected sags
 * and frequency events.
 *
 * In BYPASS mode the racks' own UPS front-ends transfer to backup when V < 0.9 pu for
 * more than one cycle - all at once - which reproduces the "large load loss" events
 * NERC reported. In ACTIVE mode, ballast-ctl owns the transfer decisions.
 */
#include "../common/ballast.h"
#include "../common/rt.h"
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __QNX__
#include <sys/neutrino.h>
#include <sched.h>
#endif

static volatile sig_atomic_t g_run = 1;
static void on_sig(int s) { (void)s; g_run = 0; }

#define TWO_PI 6.283185307179586

typedef struct {
    /* forced-oscillation mode: x'' + 2 z w x' + w^2 x = -K dP */
    double x, xd;
    double w, z, k;
    /* slow mean of P for the forcing term */
    double p_mean;
} mode_t_;

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    signal(SIGINT, on_sig); signal(SIGTERM, on_sig);

    bl_shm_t *s = bl_shm_open(1);
    if (!s) return 1;
    s->pid_plant = getpid();

#ifdef __QNX__
    {   /* QNX 8.0 keeps a 1 ms clock tick (ClockPeriod cannot be changed); sleeps are made precise
           with high-resolution timers instead (bl_rt_hires_timers). Record the tick for display. */
        struct _clockperiod now_cp;
        if (ClockPeriod(CLOCK_REALTIME, NULL, &now_cp, 0) != -1) s->clock_period_us = (float)(now_cp.nsec / 1000.0);
    }
#endif
    bl_rt_hires_timers("ballast-plant", 10000);     /* 10 us tolerance */
    bl_rt_fifo("ballast-plant", 80, 0x1);           /* CPU 0 */
    bl_rt_describe(s->sched_desc[0], sizeof s->sched_desc[0]);

    const double fs = BL_FS_HZ, dt = 1.0 / fs;
    const double vpk = BL_V_LL_KV / sqrt(3.0) * sqrt(2.0);   /* kV peak, phase */
    const double pf_ang = acos(0.98);

    mode_t_ m = { .w = TWO_PI * 0.8, .z = 0.05, .k = 0.0034, .p_mean = 60.0 };
    double theta = 0.0;
    double rack_p[BL_MAX_RACKS] = {0};
    double ess = 0.0, soc = 0.6;
    double sag_depth = 1.0, sag_until = -1.0;
    double fstep = 0.0, fstep_until = -1.0;
    double replay_t0 = 0.0;
    uint32_t last_cmd_seq = 0;
    double low_v_time[BL_MAX_RACKS] = {0};
    double ups_since[BL_MAX_RACKS] = {0};

    uint64_t idx = 0;
    double pdec_acc = 0.0; int pdec_n = 0;
    const int dec = (int)(BL_FS_HZ / BL_PWR_FS_HZ);

    double t0 = bl_now_s();
    if (bl_shm_reattached) {   /* restarted under SLM: continue the sample stream where it stopped */
        idx = atomic_load(&s->w_head);
        t0 -= (double)idx / fs;
        last_cmd_seq = atomic_load(&s->cmd_plant.seq);
        soc = s->soc;
        fprintf(stderr, "ballast-plant: resuming at sample %llu\n", (unsigned long long)idx);
    }
    double next = bl_now_s();
    fprintf(stderr, "ballast-plant: running (fs=%u Hz)\n", BL_FS_HZ);

    while (g_run) {
        /* generate the samples that are due by "now" (1 ms batches) */
        next += 0.001;
        bl_sleep_until(next);
        uint64_t due = (uint64_t)((bl_now_s() - t0) * fs);
        if (due > idx + fs) idx = due - (uint64_t)fs;   /* never try to catch up > 1 s */

        /* commands from ops */
        uint32_t cs = atomic_load(&s->cmd_plant.seq);
        if (cs != last_cmd_seq) {
            last_cmd_seq = cs;
            double t_now = (double)idx * dt;
            if (s->cmd_plant.kind == BL_CMD_INJECT_SAG) {
                sag_depth = s->cmd_plant.a;
                sag_until = t_now + s->cmd_plant.b / 1000.0;
            } else if (s->cmd_plant.kind == BL_CMD_INJECT_FREQ) {
                fstep = s->cmd_plant.a;
                fstep_until = t_now + s->cmd_plant.b / 1000.0;
            } else if (s->cmd_plant.kind == BL_CMD_REPLAY) {
                if (s->cmd_plant.a > 0.5f && s->replay_n >= 2 && s->replay_n <= BL_REPLAY_MAX && s->replay_dt_s > 0) {
                    replay_t0 = t_now; atomic_store(&s->replay_active, 1);
                } else atomic_store(&s->replay_active, 0);
            }
        }

        uint32_t mode = atomic_load(&s->mode);
        uint32_t nr = atomic_load(&s->n_racks);

        while (idx < due && g_run) {
            double t = (double)idx * dt;

            /* ---- facility load ---- */
            double p_racks = 0.0;
            for (uint32_t i = 0; i < nr && i < BL_MAX_RACKS; i++) {
                bl_rack_t *r = &s->racks[i];
                double target = 0.0;
                if (atomic_load(&r->online) && !atomic_load(&r->on_ups)) {
                    double act = atomic_load(&r->busy) ? 1.0 : (double)r->filler_cmd;
                    /* a real GPU rack: scale its MEASURED watts into the rack's MW range */
                    if (r->src == BL_SRC_GPU && r->rated_w > r->idle_w && bl_now_s() - r->meas_t < 0.5) {
                        act = (r->meas_w - r->idle_w) / (r->rated_w - r->idle_w);
                        if (act < 0) act = 0;
                        if (act > 1.2) act = 1.2;
                    }
                    target = BL_RACK_IDLE_MW + (BL_RACK_BUSY_MW - BL_RACK_IDLE_MW) * act;
                    r->activity = (float)act;
                }
                /* GPU/PSU power slew: ~15 ms time constant */
                rack_p[i] += (target - rack_p[i]) * (dt / 0.015);
                r->p_mw = (float)rack_p[i];
                p_racks += rack_p[i];
            }
            double cooling = BL_COOLING_MW + 0.6 * sin(TWO_PI * t / 97.0);

            /* ---- energy storage (command from ctl, limited) ---- */
            double ess_cmd = (mode == BL_MODE_ACTIVE) ? s->ess_cmd_mw : 0.0;
            if (ess_cmd > BL_ESS_MAX_MW) ess_cmd = BL_ESS_MAX_MW;
            if (ess_cmd < -BL_ESS_MAX_MW) ess_cmd = -BL_ESS_MAX_MW;
            if (soc <= 0.05 && ess_cmd > 0) ess_cmd = 0;
            if (soc >= 0.95 && ess_cmd < 0) ess_cmd = 0;
            ess += (ess_cmd - ess) * (dt / 0.010);          /* inverter response ~10 ms */
            soc -= ess * dt / 3600.0 / BL_ESS_MWH;

            double p = p_racks + cooling - ess;

            /* ---- grid: forced-oscillation mode excited by load deviation ---- */
            m.p_mean += (p - m.p_mean) * (dt / 20.0);
            double dp = p - m.p_mean;
            double xdd = -2.0 * m.z * m.w * m.xd - m.w * m.w * m.x - m.k * dp;
            m.xd += xdd * dt;
            m.x += m.xd * dt;
            double f = BL_F_NOM_HZ + m.x + ((t < fstep_until) ? fstep : 0.0);
            if (atomic_load_explicit(&s->replay_active, memory_order_relaxed)) {
                /* real recorded event: its per-unit deviation, applied to the 60 Hz model */
                double tr = t - replay_t0, pos = tr / s->replay_dt_s;
                uint32_t i0 = (uint32_t)pos;
                if (i0 + 1 >= s->replay_n) { atomic_store(&s->replay_active, 0); }
                else {
                    double a = pos - (double)i0;
                    double dfpu = s->replay_df_pu[i0] * (1.0 - a) + s->replay_df_pu[i0 + 1] * a;
                    f = BL_F_NOM_HZ * (1.0 + dfpu) + m.x;
                    s->replay_t_s = (float)tr;
                }
            }

            /* ---- voltage: source (with sag) minus drop across the line ---- */
            double vsrc = (t < sag_until) ? sag_depth : 1.0;
            double v_pu = vsrc - 0.00035 * p;
            if (v_pu < 0.05) v_pu = 0.05;

            /* ---- native UPS behaviour of the racks (BYPASS: all transfer at once) ---- */
            if (mode == BL_MODE_BYPASS) {
                for (uint32_t i = 0; i < nr && i < BL_MAX_RACKS; i++) {
                    bl_rack_t *r = &s->racks[i];
                    if (!atomic_load(&r->online)) continue;
                    if (v_pu < 0.9) {
                        low_v_time[i] += dt;
                        if (low_v_time[i] > 1.0 / 60.0 && !atomic_load(&r->on_ups)) {
                            atomic_store(&r->on_ups, 1);
                            ups_since[i] = t;
                        }
                    } else {
                        low_v_time[i] = 0.0;
                        /* UPS returns to grid after 5 s of healthy voltage, all together */
                        if (atomic_load(&r->on_ups) && t - ups_since[i] > 5.0 && t > sag_until + 5.0)
                            atomic_store(&r->on_ups, 0);
                    }
                }
            }

            /* ---- waveforms ---- */
            theta += TWO_PI * f * dt;
            if (theta > TWO_PI) theta -= TWO_PI;
            double i_rms_ka = (p * 1e6) / (sqrt(3.0) * BL_V_LL_KV * 1e3 * (v_pu > 0.2 ? v_pu : 0.2) * 0.98) / 1e3;
            double ipk = i_rms_ka * sqrt(2.0);
            double vp = vpk * v_pu;

            bl_sample_t *sm = &s->ring[idx % BL_RING_SAMPLES];
            sm->idx = idx;
            sm->t_s = t;
            sm->va = (float)(vp * sin(theta));
            sm->vb = (float)(vp * sin(theta - TWO_PI / 3.0));
            sm->vc = (float)(vp * sin(theta + TWO_PI / 3.0));
            sm->ia = (float)(ipk * sin(theta - pf_ang));
            sm->ib = (float)(ipk * sin(theta - pf_ang - TWO_PI / 3.0));
            sm->ic = (float)(ipk * sin(theta - pf_ang + TWO_PI / 3.0));
            sm->p_mw = (float)p;
            sm->f_hz = (float)f;
            sm->v_pu = (float)v_pu;
            sm->rt_active = (uint8_t)(atomic_load(&s->rt_state) != BL_RT_NORMAL);
            idx++;
            atomic_store_explicit(&s->w_head, idx, memory_order_release);

            pdec_acc += p;
            if (++pdec_n == dec) {
                uint64_t ph = atomic_load(&s->p_head);
                s->p_ring[ph % BL_PWR_RING] = (float)(pdec_acc / dec);
                atomic_store_explicit(&s->p_head, ph + 1, memory_order_release);
                pdec_acc = 0.0; pdec_n = 0;
            }
            s->ess_mw = (float)ess;
            s->soc = (float)soc;
        }
    }
    fprintf(stderr, "ballast-plant: stopped\n");
    bl_shm_close(s);
    return 0;
}
