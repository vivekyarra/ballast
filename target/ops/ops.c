/*
 * ballast-ops - operator gateway (best effort: SCHED_SPORADIC budget on CPU 3, abilities dropped).
 *
 *  - serves web/ (wall, console, rack pages) and COMTRADE event files
 *  - fleet coordinator: training "step clock" for phone, GPU and virtual racks
 *  - forwards ballast-ctl actuation (filler, stagger offset) to racks
 *  - streams telemetry / spectrum / waveform to UIs; relays operator commands
 *  - "stress" command spins CPU in this process to show that the recorder and controller are isolated from it
 */
#include "../common/ballast.h"
#include "net/net.h"
#include "../common/ctlmsg.h"
#include "../common/rt.h"
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define STEP_PERIOD_MS 1250.0
#define STEP_WORK_MS   750.0

static volatile sig_atomic_t g_run = 1;
static void on_sig(int s) { (void)s; g_run = 0; }

static bl_shm_t *S;
static bl_srv_t *SRV;
static char g_events[200] = "/tmp/ballast/events";
static double g_t0;
static int g_virtual_wanted = 3;
static volatile int g_stress = 0;
static volatile int g_escalation = -1;   /* -1 untested, 0 allowed, else errno */
static volatile uint32_t g_stress_mask = 0x8;   /* core the stress load runs on */

typedef struct { int rack; int is_rack; } conn_info_t;
static bl_conn_t *g_rack_conn[BL_MAX_RACKS];

static double now_ms(void) { return (bl_now_s() - g_t0) * 1000.0; }

/* ---------------------------------------------------------------- racks */
static int alloc_rack(uint32_t src, const char *name)
{
    for (int i = 0; i < BL_MAX_RACKS; i++) {
        bl_rack_t *r = &S->racks[i];
        if (!atomic_load(&r->online)) {
            r->src = src;
            snprintf(r->name, sizeof r->name, "%s", name ? name : "");
            atomic_store(&r->busy, 0);
            atomic_store(&r->on_ups, 0);
            atomic_store(&r->online, 1);
            if ((uint32_t)(i + 1) > atomic_load(&S->n_racks)) atomic_store(&S->n_racks, (uint32_t)(i + 1));
            return i;
        }
    }
    return -1;
}

static void free_rack(int i)
{
    if (i < 0) return;
    atomic_store(&S->racks[i].online, 0);
    atomic_store(&S->racks[i].busy, 0);
    S->racks[i].src = BL_SRC_NONE;
}

static int count_src(uint32_t src)
{
    int n = 0;
    for (int i = 0; i < BL_MAX_RACKS; i++)
        if (atomic_load(&S->racks[i].online) && S->racks[i].src == src) n++;
    return n;
}

static void balance_virtual(void)
{
    while (count_src(BL_SRC_VIRTUAL) < g_virtual_wanted && alloc_rack(BL_SRC_VIRTUAL, "virtual rack") >= 0) { }
    while (count_src(BL_SRC_VIRTUAL) > g_virtual_wanted) {
        for (int i = BL_MAX_RACKS - 1; i >= 0; i--)
            if (atomic_load(&S->racks[i].online) && S->racks[i].src == BL_SRC_VIRTUAL) { free_rack(i); break; }
    }
}

/* ---------------------------------------------------------------- server callbacks */
static void on_ws_open(bl_conn_t *c, const char *path, void *u)
{
    (void)u;
    conn_info_t *ci = calloc(1, sizeof *ci);
    ci->rack = -1;
    ci->is_rack = !strcmp(path, "/ws/rack");
    bl_conn_set_user(c, ci);
}

static void on_ws_close(bl_conn_t *c, void *u)
{
    (void)u;
    conn_info_t *ci = bl_conn_user(c);
    if (!ci) return;
    if (ci->rack >= 0) { g_rack_conn[ci->rack] = NULL; free_rack(ci->rack); balance_virtual(); }
    free(ci);
}

/* control plane: every operator command goes to ballast-ctl (QNX: MsgSend with priority
   inheritance; the controller validates and applies it) */
static void send_cmd(uint32_t kind, float a, float b)
{
    int r = bl_ctl_command(S, kind, a, b, NULL);
    if (r) fprintf(stderr, "ballast-ops: command %u rejected or controller unreachable (%d)\n", kind, r);
}
static void cmd_ctl(uint32_t kind, float a, float b)   { send_cmd(kind, a, b); }
static void cmd_plant(uint32_t kind, float a, float b) { send_cmd(kind, a, b); }


/* ================================================================ real grid-event replay
 * web/grid-events/<id>.csv: '#' header lines (name, nominal_hz, source, licence, ...), then
 * "t_s,f_hz" at a fixed spacing. The plant plays the per-unit deviation (f - nominal) / nominal
 * on the 60 Hz model; with Ballast ACTIVE the controller answers with its frequency response.
 * Results (nadir, response, energy) are measured here and broadcast when the replay ends. */
static char g_web[260] = "web";
static struct {
    int running; double t0;
    double nadir_hz, nadir_t, ffr_peak, ffr_mwh, p_pre, p_min, first_resp_t, below_t;
    uint32_t mode; uint64_t events0;
    char id[48], name[64];
} RP;

static int replay_load(const char *id, double max_s)
{
    for (const char *c = id; *c; c++)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '-')) return -1;
    char path[400]; snprintf(path, sizeof path, "%s/grid-events/%s.csv", g_web, id);
    FILE *f = fopen(path, "rb"); if (!f) return -1;
    char line[512], name[64] = ""; double nom = 0, t_prev = -1, dt = 0; uint32_t n = 0;
    static float df[BL_REPLAY_MAX];
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#') {
            if (!strncmp(line, "# name: ", 8)) { snprintf(name, sizeof name, "%.63s", line + 8); name[strcspn(name, "\r\n")] = 0; }
            else if (!strncmp(line, "# nominal_hz: ", 14)) nom = atof(line + 14);
            continue;
        }
        double t, hz;
        if (sscanf(line, "%lf,%lf", &t, &hz) != 2) continue;          /* header row */
        if (n >= BL_REPLAY_MAX || (max_s > 0 && t > max_s)) break;
        if (t_prev >= 0) { double d = t - t_prev; if (dt == 0) dt = d; else if (fabs(d - dt) > 1e-6) { fclose(f); return -1; } }
        t_prev = t;
        df[n++] = (float)((hz - nom) / nom);
    }
    fclose(f);
    if (nom <= 0 || n < 2 || dt <= 0) return -1;
    if (atomic_load(&S->replay_active)) return -1;
    memcpy(S->replay_df_pu, df, n * sizeof df[0]);
    S->replay_n = n; S->replay_dt_s = (float)dt;
    snprintf(S->replay_name, sizeof S->replay_name, "%s", name[0] ? name : id);
    snprintf(RP.id, sizeof RP.id, "%s", id); snprintf(RP.name, sizeof RP.name, "%s", S->replay_name);
    return 0;
}

static double latest_f(void)
{
    uint64_t wh = atomic_load(&S->w_head);
    return wh ? S->ring[(wh - 1) % BL_RING_SAMPLES].f_hz : BL_F_NOM_HZ;
}
static double latest_p(void)
{
    uint64_t wh = atomic_load(&S->w_head);
    return wh ? S->ring[(wh - 1) % BL_RING_SAMPLES].p_mw : 0;
}

static void replay_start(const char *id, double max_s)
{
    if (RP.running || replay_load(id, max_s) != 0) { fprintf(stderr, "ballast-ops: replay %s refused\n", id); return; }
    RP.running = 1; RP.t0 = now_ms(); RP.mode = atomic_load(&S->mode);
    RP.nadir_hz = 1e9; RP.nadir_t = 0; RP.ffr_peak = 0; RP.ffr_mwh = 0;
    RP.p_pre = latest_p(); RP.p_min = 1e9; RP.first_resp_t = -1; RP.below_t = -1;
    RP.events0 = atomic_load(&S->rec_events);
    cmd_plant(BL_CMD_REPLAY, 1.0f, 0);
    fprintf(stderr, "ballast-ops: replaying %s (%u points, %.1f s)\n", RP.name, S->replay_n, (S->replay_n - 1) * S->replay_dt_s);
}

static void replay_tick(double dt_s)
{
    if (!RP.running) return;
    double el = (now_ms() - RP.t0) / 1000.0;
    if (el < 0.5) return;                                   /* command in flight */
    double f = latest_f(), p = latest_p(), ffr = S->ffr_mw;
    if (f < RP.nadir_hz) { RP.nadir_hz = f; RP.nadir_t = el; }
    if (p < RP.p_min) RP.p_min = p;
    if (ffr > RP.ffr_peak) RP.ffr_peak = ffr;
    if (ffr > 0) RP.ffr_mwh += ffr * dt_s / 3600.0;
    if (RP.below_t < 0 && f < BL_F_NOM_HZ - 0.03) RP.below_t = el;          /* left the dead band */
    if (RP.first_resp_t < 0 && ffr > 1.0) RP.first_resp_t = el;              /* > 1 MW of response */
    if (atomic_load(&S->replay_active)) return;
    RP.running = 0;
    bl_jw_t w; bl_jw_init(&w); bl_jw_obj_begin(&w);
    bl_jw_key_str(&w, "t", "replay"); bl_jw_key_str(&w, "status", "done");
    bl_jw_key_str(&w, "id", RP.id); bl_jw_key_str(&w, "name", RP.name);
    bl_jw_key_str(&w, "mode", RP.mode == BL_MODE_ACTIVE ? "ACTIVE" : "BYPASS");
    bl_jw_key_num(&w, "nadir_hz", RP.nadir_hz); bl_jw_key_num(&w, "nadir_t_s", RP.nadir_t);
    bl_jw_key_num(&w, "ffr_peak_mw", RP.ffr_peak); bl_jw_key_num(&w, "ffr_mwh", RP.ffr_mwh);
    bl_jw_key_num(&w, "p_pre_mw", RP.p_pre); bl_jw_key_num(&w, "p_min_mw", RP.p_min);
    bl_jw_key_num(&w, "events", (double)(atomic_load(&S->rec_events) - RP.events0));
    bl_jw_key_str(&w, "attribution", "Supported by National Energy SO Open Data");
    bl_jw_obj_end(&w);
    char path[300]; snprintf(path, sizeof path, "%s/replay.json", g_events);
    FILE *o = fopen(path, "wb"); if (o) { fwrite(w.buf, 1, w.len, o); fclose(o); }
    bl_ws_broadcast(SRV, "/ws/ui", w.buf, w.len);
    fprintf(stderr, "ballast-ops: replay done: nadir %.3f Hz, response peak %.1f MW, %.2f MWh (%s)\n",
            RP.nadir_hz, RP.ffr_peak, RP.ffr_mwh, RP.mode == BL_MODE_ACTIVE ? "ACTIVE" : "BYPASS");
    bl_jw_free(&w);
}

/* ================================================================ ramp rate + scoreboard */
/* max |dP/dt| over the last second, from the 100 Hz decimated power series (50 ms span) */
static double ramp_now(void)
{
    uint64_t ph = atomic_load_explicit(&S->p_head, memory_order_acquire);
    if (ph < 110) return 0;
    double mx = 0;
    for (uint64_t k = ph - 100; k < ph; k++) {
        double d = fabs(S->p_ring[k % BL_PWR_RING] - S->p_ring[(k - 5) % BL_PWR_RING]) / 0.05;
        if (d > mx) mx = d;
    }
    return mx;
}

static int racks_on_ups(void)
{
    int n = 0; uint32_t nr = atomic_load(&S->n_racks);
    for (uint32_t i = 0; i < nr && i < BL_MAX_RACKS; i++)
        if (atomic_load(&S->racks[i].online)) n += (int)atomic_load(&S->racks[i].on_ups);
    return n;
}
static int racks_online(void)
{
    int n = 0; uint32_t nr = atomic_load(&S->n_racks);
    for (uint32_t i = 0; i < nr && i < BL_MAX_RACKS; i++) n += (int)atomic_load(&S->racks[i].online);
    return n;
}

typedef struct { double osc, ramp; int dropped, have_osc, have_ramp, have_drop; } score_t;
static score_t g_score[2];           /* [BL_MODE_BYPASS], [BL_MODE_ACTIVE] */
static double g_mode_since = 0;      /* ms */
static uint32_t g_mode_seen = 99;
static double g_sag_at = -1e9;       /* ms of last injected sag */
static uint32_t g_sag_mode = 0;
static int g_sag_drop = 0;
static double g_ramp_sec[12]; static int g_ramp_i = 0; static double g_ramp_last_sec = 0;
static double g_ramp_cur = 0;

/* ramp distribution: every |dP/dt| over a 50 ms span of the 100 Hz power series, 5 MW/s bins.
   The 99th percentile is robust to a single host stall of the VM; the peak is reported too. */
#define RB 401
typedef struct { uint32_t n[RB]; uint64_t tot; double peak; } rhist_t;
static void rh_reset(rhist_t *h) { memset(h, 0, sizeof *h); }
static void rh_add(rhist_t *h, double d)
{ int b = (int)(d / 5.0); if (b >= RB) b = RB - 1; h->n[b]++; h->tot++; if (d > h->peak) h->peak = d; }
static double rh_p99(const rhist_t *h)
{
    if (!h->tot) return 0;
    uint64_t need = (uint64_t)(0.99 * (double)h->tot), c = 0;
    for (int b = 0; b < RB; b++) { c += h->n[b]; if (c >= need) return b * 5.0 + 2.5; }
    return h->peak;
}
static rhist_t g_rh_mode[2], g_rh_comm;
static int g_rh_comm_on = 0;
static uint64_t g_ramp_idx = 0;
static void ramp_ingest(int steady, int mode_idx)
{
    uint64_t ph = atomic_load_explicit(&S->p_head, memory_order_acquire);
    if (g_ramp_idx == 0 || ph - g_ramp_idx > BL_PWR_RING / 2) g_ramp_idx = ph;
    for (; g_ramp_idx < ph; g_ramp_idx++) {
        uint64_t k = g_ramp_idx; if (k < 5) continue;
        double d = fabs(S->p_ring[k % BL_PWR_RING] - S->p_ring[(k - 5) % BL_PWR_RING]) / 0.05;
        if (steady) rh_add(&g_rh_mode[mode_idx], d);
        if (g_rh_comm_on) rh_add(&g_rh_comm, d);
    }
}

static void score_tick(void)
{
    double t = now_ms();
    uint32_t mode = atomic_load(&S->mode);
    if (mode != g_mode_seen) { g_mode_seen = mode; g_mode_since = t; memset(g_ramp_sec, 0, sizeof g_ramp_sec);
                               rh_reset(&g_rh_mode[mode == BL_MODE_ACTIVE]); }
    g_ramp_cur = ramp_now();
    /* per-second maximum ramp, 12 s history */
    if (t - g_ramp_last_sec >= 1000) { g_ramp_last_sec = t; g_ramp_i = (g_ramp_i + 1) % 12; g_ramp_sec[g_ramp_i] = 0; }
    if (g_ramp_cur > g_ramp_sec[g_ramp_i]) g_ramp_sec[g_ramp_i] = g_ramp_cur;
    score_t *sc = &g_score[mode == BL_MODE_ACTIVE];
    int steady = (t - g_mode_since > 12000) && (t - g_sag_at > 15000);
    ramp_ingest(steady, mode == BL_MODE_ACTIVE);
    if (steady && t - g_mode_since > 22000) { sc->osc = S->osc_amp_mw; sc->have_osc = 1; }
    if (steady && g_rh_mode[mode == BL_MODE_ACTIVE].tot > 500) { sc->ramp = rh_p99(&g_rh_mode[mode == BL_MODE_ACTIVE]); sc->have_ramp = 1; }
    if (t - g_sag_at < 9000) {               /* sag window: count racks lost to backup */
        int d = racks_on_ups();
        if (d > g_sag_drop) g_sag_drop = d;
        score_t *ss = &g_score[g_sag_mode == BL_MODE_ACTIVE];
        ss->dropped = g_sag_drop; ss->have_drop = 1;
    }
}

static void note_sag(void) { g_sag_at = now_ms(); g_sag_mode = atomic_load(&S->mode); g_sag_drop = 0; }

static void jw_score(bl_jw_t *w, const char *key, const score_t *s)
{
    bl_jw_obj_key_begin(w, key);
    if (s->have_osc) bl_jw_key_num(w, "osc_mw", s->osc); else bl_jw_key_raw(w, "osc_mw", "null");
    if (s->have_drop) bl_jw_key_num(w, "racks_dropped", s->dropped); else bl_jw_key_raw(w, "racks_dropped", "null");
    if (s->have_ramp) bl_jw_key_num(w, "ramp_mw_s", s->ramp); else bl_jw_key_raw(w, "ramp_mw_s", "null");
    bl_jw_obj_end(w);
}

/* ================================================================ commissioning test
 * A scripted run on the live system that measures Ballast against stated limits and
 * issues a PASS/FAIL certificate. It is also the video "autopilot" (captions per phase). */
#define LIM_OSC_MW      5.0     /* forced oscillation with Ballast ON */
#define LIM_RAMP_MW_S   150.0   /* 99th-percentile ramp (50 ms spans) with Ballast ON, steady operation */
#define LIM_STRESS_PTS  5.0     /* control ticks on time under gateway stress may fall at most this
                                   many points below the same-mode baseline (skipped ticks = missed) */
#define LIM_ONTIME_PCT  90.0    /* and, absolutely, at least this share of 1 kHz ticks must be on time */
#define CPU_GATEWAY     0x8     /* the gateway's own core */
#define CPU_CONTROLLER  0x4     /* ballast-ctl's fast loop (FIFO 90) */
#define STRESS_SWITCH_S 12.0    /* stress phase: first on the gateway core, then on the controller's */

typedef struct { const char *title, *caption; double dur_s; } phase_t;
static const phase_t PH[] = {
    { "Baseline, Ballast OFF",
      "Racks train one model in lockstep. The facility's draw swings 0.8 times a second, right on a grid oscillation mode.", 25 },
    { "Grid fault, Ballast OFF",
      "A 0.7 pu voltage sag hits. Every rack's power supply jumps to backup at the same instant: the load-loss event NERC warns about.", 12 },
    { "Ballast ON",
      "Ballast takes control: a power floor, staggered steps and energy storage flatten the swing.", 30 },
    { "Grid fault, Ballast ON",
      "Same fault. Ballast holds the racks on the grid through the sag. Zero load lost, and the recorder writes the COMTRADE file.", 12 },
    { "Stress the gateway",
      "Now we flood Ballast's own web gateway, first on its own core, then on the controller's core. Its CPU budget is capped and it cannot raise its priority; the 1 kHz controller keeps its deadlines.", 24 },
    { "Verdict", "Commissioning complete.", 5 },
};
#define NPH ((int)(sizeof PH / sizeof PH[0]))

static struct {
    int running, phase;           /* phase index 0..NPH-1 */
    double phase_t0;              /* ms */
    int sag_done;
    double osc_off, osc_on, ramp_off, ramp_on, ramp_off_pk, ramp_on_pk;
    int drop_off, drop_on, racks;
    uint64_t lost0, events0, idx0, hist0[7], hist1[7];
    uint64_t bt0, bm0, bt1, bm1, st0, sm0, st1, sm1;   /* ctl ticks/missed: baseline and stress windows */
    uint64_t xt0, xm0, xt1, xm1;  /* stress sharing the controller's core */
    int st_armed, xt_armed;
    int base_armed;
    int rt_held;
    int esc;                      /* escalation result during stress */
    char done_json[4096];
} C;

static void sag(void) { note_sag(); cmd_plant(BL_CMD_INJECT_SAG, 0.7f, 300.0f); }


static void commission_broadcast_progress(void)
{
    double t_left = PH[C.phase].dur_s - (now_ms() - C.phase_t0) / 1000.0;
    if (t_left < 0) t_left = 0;
    bl_jw_t w; bl_jw_init(&w); bl_jw_obj_begin(&w);
    bl_jw_key_str(&w, "t", "commission"); bl_jw_key_str(&w, "status", "running");
    bl_jw_key_num(&w, "phase", C.phase + 1); bl_jw_key_num(&w, "phases", NPH);
    bl_jw_key_str(&w, "title", PH[C.phase].title); bl_jw_key_str(&w, "caption", PH[C.phase].caption);
    bl_jw_key_num(&w, "t_left", t_left);
    bl_jw_obj_end(&w); bl_ws_broadcast(SRV, "/ws/ui", w.buf, w.len); bl_jw_free(&w);
}

static void commission_enter(int p)
{
    C.phase = p; C.phase_t0 = now_ms(); C.sag_done = 0;
    switch (p) {
    case 0: cmd_ctl(BL_CMD_SET_MODE, 0.0f, 0); g_stress = 0; break;
    case 2: cmd_ctl(BL_CMD_SET_MODE, 1.0f, 0); break;
    case 4: for (int i = 0; i < 7; i++) C.hist0[i] = atomic_load(&S->ctl_late_hist[i]);
            C.st_armed = C.xt_armed = 0;
            g_stress_mask = CPU_GATEWAY; g_stress = 1; break;
    default: break;
    }
    commission_broadcast_progress();
}

static void add_result(bl_jw_t *w, const char *id, const char *name, const char *limit, const char *measured, int pass)
{
    bl_jw_obj_in_arr_begin(w);
    bl_jw_key_str(w, "id", id); bl_jw_key_str(w, "name", name);
    bl_jw_key_str(w, "limit", limit); bl_jw_key_str(w, "measured", measured);
    bl_jw_key_bool(w, "pass", pass);
    bl_jw_obj_end(w);
}

/* 1234567 -> "1,234,567" for human-readable certificate text */
static const char *fmt_thousands(char *out, size_t n, uint64_t v)
{
    char t[32]; int len = snprintf(t, sizeof t, "%llu", (unsigned long long)v), o = 0;
    for (int i = 0; i < len && o + 2 < (int)n; i++) {
        if (i && (len - i) % 3 == 0) out[o++] = ',';
        out[o++] = t[i];
    }
    out[o] = 0;
    return out;
}

/* criterion that only applies on QNX: shown as measured, marked N/A, not in the verdict */
static void add_result_na(bl_jw_t *w, const char *id, const char *name, const char *limit, const char *measured)
{
    char m[320]; snprintf(m, sizeof m, "N/A off QNX (measured: %s)", measured);
    bl_jw_obj_in_arr_begin(w);
    bl_jw_key_str(w, "id", id); bl_jw_key_str(w, "name", name);
    bl_jw_key_str(w, "limit", limit); bl_jw_key_str(w, "measured", m);
    bl_jw_key_raw(w, "pass", "null"); bl_jw_key_bool(w, "na", 1);
    bl_jw_obj_end(w);
}

/* ids of events recorded during the run, from index.json */
static int recent_event_ids(char ids[][16], int max, uint64_t since_count)
{
    char p[260]; snprintf(p, sizeof p, "%s/index.json", g_events);
    FILE *f = fopen(p, "rb"); if (!f) return 0;
    static char buf[1 << 20];
    size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[n] = 0;
    static char all[1024][16]; int cnt = 0;
    for (char *q = buf; (q = strstr(q, "\"id\":\"")) && cnt < 1024; q += 6) {
        char *e = strchr(q + 6, '"'); if (!e || e - (q + 6) >= 15) continue;
        memcpy(all[cnt], q + 6, (size_t)(e - (q + 6))); all[cnt][e - (q + 6)] = 0; cnt++;
    }
    int k = 0;
    for (int i = (int)since_count; i < cnt && k < max; i++) memcpy(ids[k++], all[i], 16);
    return k;
}

static void commission_finish(void)
{
    g_stress = 0;
    uint64_t lost = atomic_load(&S->rec_lost) - C.lost0;
    uint64_t samples = atomic_load(&S->rec_samples);
    uint64_t ev = atomic_load(&S->rec_events) - C.events0;
    uint64_t tot = 0, fast = 0;
    for (int i = 0; i < 7; i++) {
        uint64_t d = C.hist1[i] - C.hist0[i]; tot += d;
        if (i <= 4) fast += d;                 /* buckets < 1000 us */
    }
    double wake_pct = tot ? 100.0 * (double)fast / (double)tot : 0.0;
    char m[256], l[80];
    g_stress_mask = CPU_GATEWAY;
    bl_jw_t w; bl_jw_init(&w); bl_jw_obj_begin(&w);
    bl_jw_key_str(&w, "t", "commission"); bl_jw_key_str(&w, "status", "done");
    bl_jw_arr_begin(&w, "results");
    int all = 1, pass;

    double red = C.osc_off > 0 ? 100.0 * (1.0 - C.osc_on / C.osc_off) : 0.0;
    pass = C.osc_on <= LIM_OSC_MW;  all &= pass;
    snprintf(l, sizeof l, "<= %.1f MW", LIM_OSC_MW);
    snprintf(m, sizeof m, "%.1f MW (OFF: %.1f MW, -%.0f%%)", C.osc_on, C.osc_off, red);
    add_result(&w, "C1", "Forced oscillation, Ballast ON", l, m, pass);

    pass = C.drop_on == 0; all &= pass;
    snprintf(m, sizeof m, "%d of %d racks lost (OFF: %d of %d)", C.drop_on, C.racks, C.drop_off, C.racks);
    add_result(&w, "C2", "Ride-through, 0.7 pu sag for 300 ms", "0 racks lost", m, pass);

    pass = C.ramp_on <= LIM_RAMP_MW_S; all &= pass;
    snprintf(l, sizeof l, "<= %.0f MW/s", LIM_RAMP_MW_S);
    snprintf(m, sizeof m, "P99 %.0f MW/s, peak %.0f (OFF: P99 %.0f, peak %.0f)", C.ramp_on, C.ramp_on_pk, C.ramp_off, C.ramp_off_pk);
    add_result(&w, "C3", "Ramp rate (99th pct, 50 ms), Ballast ON", l, m, pass);

    pass = lost == 0 && ev >= 2; all &= pass;
    {   char a[32], b[32];
        snprintf(m, sizeof m, "%s lost of %s samples; %llu COMTRADE records",
                 fmt_thousands(a, sizeof a, lost), fmt_thousands(b, sizeof b, samples), (unsigned long long)ev); }
    add_result(&w, "C4", "Disturbance recording", "0 samples lost, faults recorded", m, pass);

    /* C5 and C6 test QNX scheduling and privilege mechanisms; anywhere else they are reported
       as measured but marked not applicable and left out of the verdict. */
#ifdef __QNX__
    const int on_qnx = 1;
#else
    const int on_qnx = 0;
#endif
    {   /* timing under stress: on-time ticks (skipped ticks count as missed), absolute floor AND
           no worse than the same-mode baseline, with the stress on the gateway core and then on
           the controller's own core */
        double bt = (double)(C.bt1 - C.bt0), st = (double)(C.st1 - C.st0), xt = (double)(C.xt1 - C.xt0);
        double base_on = bt > 0 ? 100.0 * (1.0 - (double)(C.bm1 - C.bm0) / bt) : 0.0;
        double str_on  = st > 0 ? 100.0 * (1.0 - (double)(C.sm1 - C.sm0) / st) : 0.0;
        double shr_on  = xt > 0 ? 100.0 * (1.0 - (double)(C.xm1 - C.xm0) / xt) : 0.0;
        pass = bt > 0 && st > 0 && xt > 0
            && str_on >= LIM_ONTIME_PCT && shr_on >= LIM_ONTIME_PCT
            && str_on >= base_on - LIM_STRESS_PTS && shr_on >= base_on - LIM_STRESS_PTS;
        snprintf(l, sizeof l, ">= %.0f%% on time, and >= baseline - %.0f pts", LIM_ONTIME_PCT, LIM_STRESS_PTS);
        snprintf(m, sizeof m, "stress on gateway core %.1f%%, on controller's core %.1f%%; baseline %.1f%% "
                 "(%.1f%% of wake-ups <= 1 ms)", str_on, shr_on, base_on, wake_pct);
        if (on_qnx) { all &= pass; add_result(&w, "C5", "1 kHz control loop meets its deadlines under gateway stress", l, m, pass); }
        else add_result_na(&w, "C5", "1 kHz control loop meets its deadlines under gateway stress", l,
                           "timing is only reported on QNX");   /* no cross-OS timing figures */
    }

    pass = (C.esc == EPERM);      /* refused by the ability lock, not some other error */
    if (C.esc == 0) snprintf(m, sizeof m, "ALLOWED");
    else if (C.esc < 0) snprintf(m, sizeof m, "not attempted");
    else snprintf(m, sizeof m, "refused (%s)", strerror(C.esc));
    if (on_qnx) { all &= pass; add_result(&w, "C6", "Gateway priority escalation", "refused", m, pass); }
    else add_result_na(&w, "C6", "Gateway priority escalation", "refused", m);
    bl_jw_arr_end(&w);

    bl_jw_key_str(&w, "verdict", all ? "PASS" : "FAIL");
    if (!on_qnx) bl_jw_key_str(&w, "scope", "Not running on QNX: C5 and C6 are not applicable and are not in the verdict.");
    struct timespec rt; clock_gettime(CLOCK_REALTIME, &rt);
    bl_jw_key_num(&w, "ts", (double)rt.tv_sec * 1000.0 + rt.tv_nsec / 1e6);
    bl_jw_key_str(&w, "note", "Example limits; set per interconnection agreement. Grid side: real-time model (hardware-in-the-loop).");
    bl_jw_arr_begin(&w, "evidence");
    char ids[8][16]; int k = recent_event_ids(ids, 8, C.idx0);
    for (int i = 0; i < k; i++) { char e[160]; snprintf(e, sizeof e, "/events/%s.cfg", ids[i]); bl_jw_str(&w, e); }
    bl_jw_arr_end(&w);
    bl_jw_obj_end(&w);

    if (w.len < sizeof C.done_json) {
        memcpy(C.done_json, w.buf, w.len); C.done_json[w.len] = 0;
        char p[260]; snprintf(p, sizeof p, "%s/commissioning.json", g_events);
        FILE *f = fopen(p, "wb"); if (f) { fwrite(w.buf, 1, w.len, f); fclose(f); }
    }
    bl_ws_broadcast(SRV, "/ws/ui", w.buf, w.len);
    fprintf(stderr, "ballast-ops: commissioning %s\n", all ? "PASS" : "FAIL");
    bl_jw_free(&w);
    C.running = 0;
}

static void commission_start(void)
{
    memset(C.done_json, 0, sizeof C.done_json);
    C.running = 1;
    C.lost0 = atomic_load(&S->rec_lost);
    C.events0 = atomic_load(&S->rec_events);
    { static char tmp[1024][16]; C.idx0 = (uint64_t)recent_event_ids(tmp, 1024, 0); }
    C.esc = -1; C.rt_held = 0;
    C.osc_off = C.osc_on = C.ramp_off = C.ramp_on = C.ramp_off_pk = C.ramp_on_pk = 0; g_rh_comm_on = 0;
    C.base_armed = 0; C.bt0 = C.bm0 = C.bt1 = C.bm1 = C.st0 = C.sm0 = C.st1 = C.sm1 = 0; C.drop_off = C.drop_on = 0;
    C.xt0 = C.xm0 = C.xt1 = C.xm1 = 0; C.st_armed = C.xt_armed = 0;
    C.racks = racks_online();
    commission_enter(0);
}

static void commission_stop(void)
{
    if (!C.running) return;
    C.running = 0; g_stress = 0; g_stress_mask = CPU_GATEWAY;
    const char *m = "{\"t\":\"commission\",\"status\":\"stopped\"}";
    bl_ws_broadcast(SRV, "/ws/ui", m, strlen(m));
}

static void commission_tick(void)
{
    static uint32_t req_seen = 0xffffffffu;
    uint32_t req = atomic_load(&S->commission_req);
    if (req_seen == 0xffffffffu) req_seen = req;
    if (req != req_seen) { req_seen = req; if (!C.running) commission_start(); }
    if (!C.running) return;
    double el = (now_ms() - C.phase_t0) / 1000.0;
    switch (C.phase) {
    case 0: if (el >= 13.0 && el < PH[0].dur_s - 0.5 && !g_rh_comm_on) { rh_reset(&g_rh_comm); g_rh_comm_on = 1; }
            if (el >= PH[0].dur_s - 0.5) { C.osc_off = S->osc_amp_mw; C.ramp_off = rh_p99(&g_rh_comm); C.ramp_off_pk = g_rh_comm.peak; g_rh_comm_on = 0; } break;
    case 1: case 3:
        if (!C.sag_done && el >= 2.0) { sag(); C.sag_done = 1; }
        if (C.sag_done) {
            int d = racks_on_ups();
            if (C.phase == 1 && d > C.drop_off) C.drop_off = d;
            if (C.phase == 3 && d > C.drop_on) C.drop_on = d;
            if (C.phase == 3 && atomic_load(&S->rt_state) == BL_RT_HOLD) C.rt_held = 1;
        }
        break;
    case 2: if (el >= 15.0 && !C.base_armed) { C.base_armed = 1; C.bt0 = atomic_load(&S->ctl_ticks); C.bm0 = atomic_load(&S->ctl_missed); }
            if (el >= PH[2].dur_s - 0.5) { C.bt1 = atomic_load(&S->ctl_ticks); C.bm1 = atomic_load(&S->ctl_missed); }
            if (el >= 18.0 && el < PH[2].dur_s - 0.5 && !g_rh_comm_on) { rh_reset(&g_rh_comm); g_rh_comm_on = 1; }
            if (el >= PH[2].dur_s - 0.5) { C.osc_on = S->osc_amp_mw; C.ramp_on = rh_p99(&g_rh_comm); C.ramp_on_pk = g_rh_comm.peak; g_rh_comm_on = 0; } break;
    case 4: if (g_escalation != -1) C.esc = g_escalation;
            /* window A: stress on the gateway's own core (2 s settle, then to just before the switch) */
            if (el >= 2.0 && !C.st_armed) { C.st_armed = 1; C.st0 = atomic_load(&S->ctl_ticks); C.sm0 = atomic_load(&S->ctl_missed); }
            if (el < STRESS_SWITCH_S - 0.5) { C.st1 = atomic_load(&S->ctl_ticks); C.sm1 = atomic_load(&S->ctl_missed); }
            /* window B: stress moved onto the controller's core; FIFO 90 must still preempt it */
            if (el >= STRESS_SWITCH_S) g_stress_mask = CPU_CONTROLLER;
            if (el >= STRESS_SWITCH_S + 2.0 && !C.xt_armed) { C.xt_armed = 1; C.xt0 = atomic_load(&S->ctl_ticks); C.xm0 = atomic_load(&S->ctl_missed); }
            if (C.xt_armed && el < PH[4].dur_s - 0.2) { C.xt1 = atomic_load(&S->ctl_ticks); C.xm1 = atomic_load(&S->ctl_missed); }
            if (el >= PH[4].dur_s - 0.2)
                for (int i = 0; i < 7; i++) C.hist1[i] = atomic_load(&S->ctl_late_hist[i]);
            break;
    default: break;
    }
    if (el >= PH[C.phase].dur_s) {
        if (C.phase == 4) g_stress = 0;
        if (C.phase + 1 < NPH) commission_enter(C.phase + 1);
        else commission_finish();
    }
}


static void *stress_thread(void *arg)
{
    (void)arg;
    bl_rt_sporadic("ballast-ops/stress", 10, 1, 25.0, 100.0);
    uint32_t mask = 0x8;
    bl_rt_runmask("ballast-ops/stress", mask);   /* best-effort core */
    volatile double x = 0;
    for (;;) {
        uint32_t want = g_stress ? g_stress_mask : 0x8;
        if (want != mask) {
            mask = want;
            fprintf(stderr, "ballast-ops: stress load moved to CPU mask 0x%x\n", mask);
            bl_rt_runmask("ballast-ops/stress", mask);
        }
        if (g_stress && g_escalation == -1) {
            /* a compromised gateway would try to outrank the recorder/controller */
            g_escalation = bl_rt_try_escalate(99);
            fprintf(stderr, "ballast-ops: escalation to FIFO 99 %s\n",
                    g_escalation ? strerror(g_escalation) : "ALLOWED");
        }
        if (!g_stress) g_escalation = -1;
        if (g_stress) { for (int i = 0; i < 2000000; i++) x += sqrt((double)i); }
        else usleep(50000);
    }
    return NULL;
}

static void on_ws_text(bl_conn_t *c, const char *msg, size_t len, void *u)
{
    (void)u; (void)len;
    conn_info_t *ci = bl_conn_user(c);
    char t[32] = "";
    if (!bl_json_get_str(msg, "t", t, sizeof t)) return;

    if (ci && ci->is_rack) {
        if (!strcmp(t, "hello") && ci->rack < 0) {
            char name[32] = "phone";
            bl_json_get_str(msg, "name", name, sizeof name);
            /* make room: a phone takes the place of a virtual rack */
            if (count_src(BL_SRC_VIRTUAL) > 0) {
                for (int i = BL_MAX_RACKS - 1; i >= 0; i--)
                    if (atomic_load(&S->racks[i].online) && S->racks[i].src == BL_SRC_VIRTUAL) { free_rack(i); break; }
            }
            char src[16] = "phone";
            bl_json_get_str(msg, "src", src, sizeof src);
            int is_gpu = !strcmp(src, "gpu");
            int r = alloc_rack(is_gpu ? BL_SRC_GPU : BL_SRC_PHONE, name);
            ci->rack = r;
            if (r >= 0) {
                g_rack_conn[r] = c;
                if (is_gpu) {
                    double rated = 0, idle = 0;
                    bl_json_get_num(msg, "rated_w", &rated);
                    bl_json_get_num(msg, "idle_w", &idle);
                    S->racks[r].rated_w = (float)rated;
                    S->racks[r].idle_w = (float)idle;
                    S->racks[r].meas_w = 0; S->racks[r].meas_t = 0;
                }
            }
            bl_jw_t w; bl_jw_init(&w); bl_jw_obj_begin(&w);
            bl_jw_key_str(&w, "t", "welcome"); bl_jw_key_num(&w, "rack", r);
            bl_jw_key_str(&w, "label", r >= 0 ? S->racks[r].label : "FULL");
            bl_jw_obj_end(&w); bl_ws_send(c, w.buf, w.len); bl_jw_free(&w);
        } else if (!strcmp(t, "busy") && ci->rack >= 0) {
            int on = 0; double n = 0;
            bl_json_get_bool(msg, "on", &on);
            bl_json_get_num(msg, "n", &n);
            atomic_store(&S->racks[ci->rack].busy, (uint32_t)on);
            S->racks[ci->rack].step_n = (uint32_t)n;
        } else if (!strcmp(t, "power") && ci->rack >= 0) {
            double w = 0;
            if (bl_json_get_num(msg, "w", &w)) {
                S->racks[ci->rack].meas_w = (float)w;
                S->racks[ci->rack].meas_t = bl_now_s();
            }
        }
        return;
    }
    /* UI commands */
    if (!strcmp(t, "commission")) {
        char a[16] = ""; bl_json_get_str(msg, "action", a, sizeof a);
        if (!strcmp(a, "start") && !C.running) commission_start();
        else if (!strcmp(a, "stop")) commission_stop();
        return;
    }
    if (C.running && (!strcmp(t, "set_mode") || !strcmp(t, "inject") || !strcmp(t, "stress") || !strcmp(t, "replay"))) return;
    if (!strcmp(t, "replay")) {
        char id[48] = "", a[16] = "start"; double max_s = 0;
        bl_json_get_str(msg, "event", id, sizeof id); bl_json_get_str(msg, "action", a, sizeof a);
        bl_json_get_num(msg, "max_s", &max_s);
        if (!strcmp(a, "stop")) { cmd_plant(BL_CMD_REPLAY, 0.0f, 0); }
        else replay_start(id, max_s);
        return;
    }
    if (!strcmp(t, "set_mode")) {
        char m[16] = ""; bl_json_get_str(msg, "mode", m, sizeof m);
        cmd_ctl(BL_CMD_SET_MODE, !strcmp(m, "ACTIVE") ? 1.0f : 0.0f, 0);
    } else if (!strcmp(t, "inject")) {
        char k[16] = ""; double a = 0, d = 200;
        bl_json_get_str(msg, "kind", k, sizeof k);
        bl_json_get_num(msg, "dur_ms", &d);
        if (!strcmp(k, "sag")) { a = 0.7; bl_json_get_num(msg, "depth_pu", &a); note_sag(); cmd_plant(BL_CMD_INJECT_SAG, (float)a, (float)d); }
        else if (!strcmp(k, "freq")) { a = -0.2; bl_json_get_num(msg, "df_hz", &a); cmd_plant(BL_CMD_INJECT_FREQ, (float)a, (float)d); }
    } else if (!strcmp(t, "stress")) {
        int on = 0; bl_json_get_bool(msg, "on", &on); g_stress = on;
    } else if (!strcmp(t, "virtual_racks")) {
        double n = 3; bl_json_get_num(msg, "count", &n);
        g_virtual_wanted = (int)(n < 0 ? 0 : n > 12 ? 12 : n);
        balance_virtual();
    }
}

static int reply_file(bl_conn_t *c, const char *path, const char *ctype)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)(n > 0 ? n : 1));
    size_t got = fread(b, 1, (size_t)(n > 0 ? n : 0), f);
    fclose(f);
    bl_http_reply(c, 200, ctype, b, got);
    free(b);
    return 1;
}

static char g_last_tel[8192];
static size_t g_last_tel_len;

static int on_http(bl_conn_t *c, const char *method, const char *path, void *u)
{
    (void)u; (void)method;
    if (!strcmp(path, "/")) return bl_http_redirect(c, "/wall.html"), 1;
    if (!strcmp(path, "/events/") || !strcmp(path, "/events")) {
        char p[260]; snprintf(p, sizeof p, "%s/index.json", g_events);
        if (!reply_file(c, p, "application/json")) bl_http_reply(c, 200, "application/json", "[]", 2);
        return 1;
    }
    if (!strncmp(path, "/events/", 8)) {
        const char *f = path + 8;
        if (strstr(f, "..") || strchr(f, '/')) { bl_http_reply(c, 403, "text/plain", "forbidden", 9); return 1; }
        char p[260]; snprintf(p, sizeof p, "%s/%s", g_events, f);
        if (!reply_file(c, p, "text/plain")) bl_http_reply(c, 404, "text/plain", "not found", 9);
        return 1;
    }
    if (!strcmp(path, "/commissioning.json")) {
        if (C.done_json[0]) bl_http_reply(c, 200, "application/json", C.done_json, strlen(C.done_json));
        else { char p[260]; snprintf(p, sizeof p, "%s/commissioning.json", g_events);
               if (!reply_file(c, p, "application/json")) bl_http_reply(c, 200, "application/json", "{}", 2); }
        return 1;
    }
    if (!strcmp(path, "/replay.json")) {           /* result of the last real-event replay */
        char p[300]; snprintf(p, sizeof p, "%s/replay.json", g_events);
        if (!reply_file(c, p, "application/json")) bl_http_reply(c, 200, "application/json", "{}", 2);
        return 1;
    }
    if (!strcmp(path, "/api/status")) {
        bl_http_reply(c, 200, "application/json", g_last_tel, g_last_tel_len);
        return 1;
    }
    return 0;
}

/* ---------------------------------------------------------------- periodic work */
static const char *mode_s(uint32_t m) { return m == BL_MODE_ACTIVE ? "ACTIVE" : "BYPASS"; }
static const char *rt_s(uint32_t r)
{
    switch (r) { case BL_RT_HOLD: return "HOLD"; case BL_RT_STAGGER: return "STAGGER";
                 case BL_RT_RECOVER: return "RECOVER"; default: return "NORMAL"; }
}
static const char *src_s(uint32_t s)
{
    switch (s) { case BL_SRC_VIRTUAL: return "virtual"; case BL_SRC_PHONE: return "phone"; case BL_SRC_GPU: return "gpu"; default: return "none"; }
}

static void send_telemetry(void)
{
    uint64_t wh = atomic_load(&S->w_head);
    const bl_sample_t *sm = wh ? &S->ring[(wh - 1) % BL_RING_SAMPLES] : NULL;
    bl_jw_t w; bl_jw_init(&w); bl_jw_obj_begin(&w);
    bl_jw_key_str(&w, "t", "telemetry");
    bl_jw_key_num(&w, "ts", now_ms());
    bl_jw_key_num(&w, "p_mw", sm ? sm->p_mw : 0);
    bl_jw_key_num(&w, "v_pu", sm ? sm->v_pu : 0);
    bl_jw_key_num(&w, "f_hz", sm ? sm->f_hz : 60);
    bl_jw_key_num(&w, "ess_mw", S->ess_mw);
    bl_jw_key_num(&w, "soc", S->soc);
    bl_jw_key_num(&w, "osc_amp_mw", S->osc_amp_mw);
    bl_jw_key_num(&w, "osc_hz", S->osc_hz);
    bl_jw_key_bool(&w, "osc_alarm", (int)atomic_load(&S->osc_alarm));
    bl_jw_key_str(&w, "mode", mode_s(atomic_load(&S->mode)));
    bl_jw_key_str(&w, "rt_state", rt_s(atomic_load(&S->rt_state)));
    bl_jw_arr_begin(&w, "racks");
    uint32_t nr = atomic_load(&S->n_racks);
    for (uint32_t i = 0; i < nr && i < BL_MAX_RACKS; i++) {
        bl_rack_t *r = &S->racks[i];
        if (!atomic_load(&r->online)) continue;
        bl_jw_obj_in_arr_begin(&w);
        bl_jw_key_num(&w, "id", i);
        bl_jw_key_str(&w, "label", r->label);
        bl_jw_key_str(&w, "src", src_s(r->src));
        bl_jw_key_str(&w, "name", r->name);
        bl_jw_key_bool(&w, "busy", (int)atomic_load(&r->busy));
        bl_jw_key_bool(&w, "on_ups", (int)atomic_load(&r->on_ups));
        bl_jw_key_num(&w, "p_mw", r->p_mw);
        bl_jw_key_num(&w, "filler", r->filler_cmd);
        bl_jw_key_num(&w, "offset_ms", r->offset_ms_cmd);
        if (r->src == BL_SRC_GPU) bl_jw_key_num(&w, "gpu_w", r->meas_w);
        bl_jw_key_bool(&w, "online", 1);
        bl_jw_obj_end(&w);
    }
    bl_jw_arr_end(&w);
    bl_jw_obj_key_begin(&w, "counters");
    bl_jw_key_num(&w, "samples", (double)atomic_load(&S->rec_samples));
    bl_jw_key_num(&w, "lost", (double)atomic_load(&S->rec_lost));
    bl_jw_key_num(&w, "ctl_ticks", (double)atomic_load(&S->ctl_ticks));
    bl_jw_key_num(&w, "ctl_missed", (double)atomic_load(&S->ctl_missed));
    bl_jw_key_num(&w, "events", (double)atomic_load(&S->rec_events));
    bl_jw_obj_end(&w);
    bl_jw_key_num(&w, "ctl_exec_us", S->ctl_exec_us);
    bl_jw_key_num(&w, "ctl_wcet_us", S->ctl_wcet_us);
    bl_jw_key_num(&w, "clock_period_us", S->clock_period_us);
    bl_jw_arr_begin(&w, "ctl_late_hist");      /* <50,<100,<250,<500,<1000,<5000,>=5000 us */
    for (int i = 0; i < 7; i++) bl_jw_num(&w, (double)atomic_load(&S->ctl_late_hist[i]));
    bl_jw_arr_end(&w);
    bl_jw_obj_key_begin(&w, "sched");
    bl_jw_key_str(&w, "plant", S->sched_desc[0]); bl_jw_key_str(&w, "rec", S->sched_desc[1]);
    bl_jw_key_str(&w, "ctl", S->sched_desc[2]);   bl_jw_key_str(&w, "ops", S->sched_desc[3]);
    bl_jw_obj_end(&w);
    bl_jw_key_bool(&w, "stress", g_stress);
    bl_jw_key_num(&w, "stress_cpu", g_stress_mask == CPU_CONTROLLER ? 2 : 3);   /* core the stress load runs on */
    bl_jw_key_num(&w, "ramp_mw_s", g_ramp_cur);
    bl_jw_key_num(&w, "ffr_mw", S->ffr_mw);
    if (atomic_load(&S->replay_active)) {
        bl_jw_obj_key_begin(&w, "replay");
        bl_jw_key_str(&w, "name", S->replay_name);
        bl_jw_key_num(&w, "t_s", S->replay_t_s);
        bl_jw_key_num(&w, "dur_s", (S->replay_n - 1) * S->replay_dt_s);
        bl_jw_obj_end(&w);
    }
    bl_jw_obj_key_begin(&w, "score");
    jw_score(&w, "bypass", &g_score[0]); jw_score(&w, "active", &g_score[1]);
    bl_jw_obj_end(&w);
    bl_jw_key_bool(&w, "commissioning", C.running);
    bl_jw_obj_key_begin(&w, "ctlplane");
#ifdef __QNX__
    bl_jw_key_str(&w, "transport", "MsgSend");
#else
    bl_jw_key_str(&w, "transport", "shm");
#endif
    bl_jw_key_num(&w, "clients", atomic_load(&S->ctl_clients));
    bl_jw_key_num(&w, "cmds", (double)atomic_load(&S->ctl_cmds));
    bl_jw_key_num(&w, "disconnects", atomic_load(&S->ctl_disconnects));
    bl_jw_key_num(&w, "last_cmd_prio", S->ctl_last_cmd_prio);
    bl_jw_obj_end(&w);
    bl_jw_key_str(&w, "escalation", g_escalation == -1 ? "untested" : g_escalation == 0 ? "ALLOWED" : "refused");
    bl_jw_obj_end(&w);
    if (w.len < sizeof g_last_tel) { memcpy(g_last_tel, w.buf, w.len); g_last_tel_len = w.len; }
    bl_ws_broadcast(SRV, "/ws/ui", w.buf, w.len);
    bl_jw_free(&w);
}

static void send_spectrum_and_wave(void)
{
    bl_jw_t w; bl_jw_init(&w); bl_jw_obj_begin(&w);
    bl_jw_key_str(&w, "t", "spectrum");
    bl_jw_key_num(&w, "f0", 0.1); bl_jw_key_num(&w, "df", 0.1); bl_jw_key_num(&w, "window_s", 20);
    bl_jw_arr_begin(&w, "amp");
    for (int i = 0; i < 200; i++) bl_jw_num(&w, S->spectrum[i]);
    bl_jw_arr_end(&w);
    bl_jw_obj_end(&w);
    bl_ws_broadcast(SRV, "/ws/ui", w.buf, w.len);
    bl_jw_free(&w);

    uint64_t wh = atomic_load(&S->w_head);
    if (wh < 160) return;
    bl_jw_init(&w); bl_jw_obj_begin(&w);
    bl_jw_key_str(&w, "t", "wave"); bl_jw_key_num(&w, "fs", BL_FS_HZ);
    bl_jw_arr_begin(&w, "va");
    for (uint64_t i = wh - 160; i < wh; i++) bl_jw_num(&w, S->ring[i % BL_RING_SAMPLES].va);
    bl_jw_arr_end(&w);
    bl_jw_arr_begin(&w, "ia");
    for (uint64_t i = wh - 160; i < wh; i++) bl_jw_num(&w, S->ring[i % BL_RING_SAMPLES].ia);
    bl_jw_arr_end(&w);
    bl_jw_obj_end(&w);
    bl_ws_broadcast(SRV, "/ws/ui", w.buf, w.len);
    bl_jw_free(&w);
}

/* broadcast the newest event from index.json when the recorder's counter moves */
static void check_events(void)
{
    static uint64_t seen = 0;
    uint64_t n = atomic_load(&S->rec_events);
    if (n == seen) return;
    seen = n;
    char p[260]; snprintf(p, sizeof p, "%s/index.json", g_events);
    FILE *f = fopen(p, "rb"); if (!f) return;
    static char buf[1 << 16];
    size_t got = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[got] = 0;
    char *last = strrchr(buf, '{'); if (!last) return;
    char *end = strchr(last, '}'); if (!end) return;
    end[1] = 0;
    /* re-emit as an event message: {"t":"event", ...fields} */
    char out[1200];
    int k = snprintf(out, sizeof out, "{\"t\":\"event\",%s", last + 1);
    if (k > 0 && (size_t)k < sizeof out) bl_ws_broadcast(SRV, "/ws/ui", out, (size_t)k);
}

/* fleet: step clock for phones and GPUs, schedule for virtual racks */
static void fleet_tick(void)
{
    static double next_step = 0; static uint32_t step_n = 0;
    static double virt_jit[BL_MAX_RACKS];
    double t = now_ms();
    if (t >= next_step) {
        step_n++;
        next_step = (next_step == 0 ? t : next_step) + STEP_PERIOD_MS;
        for (int i = 0; i < BL_MAX_RACKS; i++) {
            bl_rack_t *r = &S->racks[i];
            if (!atomic_load(&r->online)) continue;
            r->step_n = step_n;
            virt_jit[i] = (double)(rand() % 20);
            /* connected racks (phones and real GPUs) get the step and their actuation */
            if ((r->src == BL_SRC_PHONE || r->src == BL_SRC_GPU) && g_rack_conn[i]) {
                bl_jw_t w; bl_jw_init(&w); bl_jw_obj_begin(&w);
                bl_jw_key_str(&w, "t", "step"); bl_jw_key_num(&w, "n", step_n);
                bl_jw_key_num(&w, "start_in_ms", 40);
                bl_jw_key_num(&w, "work_ms", STEP_WORK_MS);
                bl_jw_key_num(&w, "period_ms", STEP_PERIOD_MS);
                bl_jw_key_num(&w, "filler", r->filler_cmd);
                bl_jw_obj_end(&w); bl_ws_send(g_rack_conn[i], w.buf, w.len); bl_jw_free(&w);

                bl_jw_init(&w); bl_jw_obj_begin(&w);
                bl_jw_key_str(&w, "t", "cmd");
                bl_jw_key_num(&w, "filler", r->filler_cmd);
                bl_jw_key_num(&w, "offset_ms", r->offset_ms_cmd);
                bl_jw_key_str(&w, "state", r->filler_cmd > 0.05f ? "FLOOR" : "FREE");
                bl_jw_obj_end(&w); bl_ws_send(g_rack_conn[i], w.buf, w.len); bl_jw_free(&w);
            }
        }
    }
    /* virtual racks follow the same schedule a connected rack receives */
    double phase = t - (next_step - STEP_PERIOD_MS);
    for (int i = 0; i < BL_MAX_RACKS; i++) {
        bl_rack_t *r = &S->racks[i];
        if (!atomic_load(&r->online) || r->src != BL_SRC_VIRTUAL) continue;
        double st = 40.0 + r->offset_ms_cmd + virt_jit[i];
        double ph = fmod(phase - st + 2 * STEP_PERIOD_MS, STEP_PERIOD_MS);
        atomic_store(&r->busy, (uint32_t)(ph < STEP_WORK_MS));
    }
}

int main(int argc, char **argv)
{
    signal(SIGINT, on_sig); signal(SIGTERM, on_sig); signal(SIGPIPE, SIG_IGN);
    int port = 8080;
    const char *web = "web";
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-p") && i + 1 < argc) port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-w") && i + 1 < argc) { web = argv[++i]; snprintf(g_web, sizeof g_web, "%s", web); }
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) g_virtual_wanted = atoi(argv[++i]);
    }
    const char *d = getenv("BALLAST_EVENTS");
    if (d) snprintf(g_events, sizeof g_events, "%s", d);

    S = bl_shm_open(0);
    if (!S) return 1;
    S->pid_ops = getpid();
    g_t0 = bl_now_s();

    bl_srv_cb_t cb = { on_ws_open, on_ws_text, on_ws_close, on_http };
    SRV = bl_srv_create(port, web, &cb, NULL);
    if (!SRV) { fprintf(stderr, "ballast-ops: cannot listen on %d\n", port); return 1; }
    fprintf(stderr, "ballast-ops: http://0.0.0.0:%d/  (web root %s)\n", port, web);

    /* best-effort gateway: at most 25 ms of CPU per 100 ms at priority 10, then priority 1 */
    bl_rt_sporadic("ballast-ops", 10, 1, 25.0, 100.0);
    bl_rt_runmask("ballast-ops", 0x8);           /* CPU 3: critical work owns CPUs 0-2 */
    bl_rt_describe(S->sched_desc[3], sizeof S->sched_desc[3]);
    bl_rt_drop_privilege("ballast-ops");          /* no priority > 63, no spawn, no fork - locked */
    /* connect to the controller now: if this gateway dies, ballast-ctl gets a disconnect pulse */
    for (int i = 0; i < 50 && bl_ctl_connect() != 0; i++) usleep(100000);
    pthread_t st; pthread_create(&st, NULL, stress_thread, NULL);
    balance_virtual();

    double next_tel = 0, next_slow = 0;
    while (g_run) {
        bl_srv_poll(SRV, 5);
        fleet_tick();
        double t = now_ms();
        if (t >= next_tel) {
            next_tel = t + 50;
            score_tick();
            commission_tick();
            replay_tick(0.05);
            send_telemetry();
            static double next_prog = 0;
            if (C.running && t >= next_prog) { next_prog = t + 500; commission_broadcast_progress(); }
        }
        if (t >= next_slow) { next_slow = t + 1000; send_spectrum_and_wave(); check_events(); }
    }
    bl_srv_destroy(SRV);
    bl_shm_close(S);
    return 0;
}
