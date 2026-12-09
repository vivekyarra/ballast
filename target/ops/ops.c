/*
 * ballast-ops - operator gateway (OPS partition, best effort, budget-capped on QNX).
 *
 *  - serves web/ (wall, console, rack pages) and COMTRADE event files
 *  - fleet coordinator: training "step clock" for phone racks and simulated racks
 *  - forwards ballast-ctl actuation (filler, stagger offset) to racks
 *  - streams telemetry / spectrum / waveform to UIs; relays operator commands
 *  - "stress" command spins CPU in this process to show partition isolation
 */
#include "../common/ballast.h"
#include "net/net.h"
#include "../common/rt.h"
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
static int g_sim_wanted = 3;
static volatile int g_stress = 0;
static volatile int g_escalation = -1;   /* -1 untested, 0 allowed, else errno */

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

static void balance_sim(void)
{
    while (count_src(BL_SRC_SIM) < g_sim_wanted && alloc_rack(BL_SRC_SIM, "simulated") >= 0) { }
    while (count_src(BL_SRC_SIM) > g_sim_wanted) {
        for (int i = BL_MAX_RACKS - 1; i >= 0; i--)
            if (atomic_load(&S->racks[i].online) && S->racks[i].src == BL_SRC_SIM) { free_rack(i); break; }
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
    if (ci->rack >= 0) { g_rack_conn[ci->rack] = NULL; free_rack(ci->rack); balance_sim(); }
    free(ci);
}

static void cmd_ctl(uint32_t kind, float a, float b)
{
    S->cmd_ctl.kind = kind; S->cmd_ctl.a = a; S->cmd_ctl.b = b;
    atomic_fetch_add(&S->cmd_ctl.seq, 1);
}
static void cmd_plant(uint32_t kind, float a, float b)
{
    S->cmd_plant.kind = kind; S->cmd_plant.a = a; S->cmd_plant.b = b;
    atomic_fetch_add(&S->cmd_plant.seq, 1);
}

static void *stress_thread(void *arg)
{
    (void)arg;
    bl_rt_sporadic("ballast-ops/stress", 10, 1, 25.0, 100.0);
    bl_rt_runmask("ballast-ops/stress", 0x8);    /* best-effort core */
    volatile double x = 0;
    for (;;) {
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
            /* make room: a phone replaces a simulated rack */
            if (count_src(BL_SRC_SIM) > 0) {
                for (int i = BL_MAX_RACKS - 1; i >= 0; i--)
                    if (atomic_load(&S->racks[i].online) && S->racks[i].src == BL_SRC_SIM) { free_rack(i); break; }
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
    if (!strcmp(t, "set_mode")) {
        char m[16] = ""; bl_json_get_str(msg, "mode", m, sizeof m);
        cmd_ctl(BL_CMD_SET_MODE, !strcmp(m, "ACTIVE") ? 1.0f : 0.0f, 0);
    } else if (!strcmp(t, "inject")) {
        char k[16] = ""; double a = 0, d = 200;
        bl_json_get_str(msg, "kind", k, sizeof k);
        bl_json_get_num(msg, "dur_ms", &d);
        if (!strcmp(k, "sag")) { a = 0.7; bl_json_get_num(msg, "depth_pu", &a); cmd_plant(BL_CMD_INJECT_SAG, (float)a, (float)d); }
        else if (!strcmp(k, "freq")) { a = -0.2; bl_json_get_num(msg, "df_hz", &a); cmd_plant(BL_CMD_INJECT_FREQ, (float)a, (float)d); }
    } else if (!strcmp(t, "stress")) {
        int on = 0; bl_json_get_bool(msg, "on", &on); g_stress = on;
    } else if (!strcmp(t, "sim_racks")) {
        double n = 3; bl_json_get_num(msg, "count", &n);
        g_sim_wanted = (int)(n < 0 ? 0 : n > 12 ? 12 : n);
        balance_sim();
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
    switch (s) { case BL_SRC_SIM: return "sim"; case BL_SRC_PHONE: return "phone"; case BL_SRC_GPU: return "gpu"; default: return "none"; }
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

/* fleet: step clock for phones, schedule for simulated racks */
static void fleet_tick(void)
{
    static double next_step = 0; static uint32_t step_n = 0;
    static double sim_jit[BL_MAX_RACKS];
    double t = now_ms();
    if (t >= next_step) {
        step_n++;
        next_step = (next_step == 0 ? t : next_step) + STEP_PERIOD_MS;
        for (int i = 0; i < BL_MAX_RACKS; i++) {
            bl_rack_t *r = &S->racks[i];
            if (!atomic_load(&r->online)) continue;
            r->step_n = step_n;
            sim_jit[i] = (double)(rand() % 20);
            if (r->src == BL_SRC_PHONE && g_rack_conn[i]) {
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
    /* simulated racks follow the same schedule they would receive */
    double phase = t - (next_step - STEP_PERIOD_MS);
    for (int i = 0; i < BL_MAX_RACKS; i++) {
        bl_rack_t *r = &S->racks[i];
        if (!atomic_load(&r->online) || r->src != BL_SRC_SIM) continue;
        double st = 40.0 + r->offset_ms_cmd + sim_jit[i];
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
        else if (!strcmp(argv[i], "-w") && i + 1 < argc) web = argv[++i];
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) g_sim_wanted = atoi(argv[++i]);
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
    pthread_t st; pthread_create(&st, NULL, stress_thread, NULL);
    balance_sim();

    double next_tel = 0, next_slow = 0;
    while (g_run) {
        bl_srv_poll(SRV, 5);
        fleet_tick();
        double t = now_ms();
        if (t >= next_tel) { next_tel = t + 50; send_telemetry(); }
        if (t >= next_slow) { next_slow = t + 1000; send_spectrum_and_wave(); check_events(); }
    }
    bl_srv_destroy(SRV);
    bl_shm_close(S);
    return 0;
}
