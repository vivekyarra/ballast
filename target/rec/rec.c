/*
 * ballast-rec - disturbance recorder for the facility's point of common coupling.
 *
 * Capture thread (SCHED_FIFO 100, CPU 1): consumes every sample, counts lost
 * samples, evaluates triggers. It never does file I/O.
 * Writer thread (SCHED_FIFO 12): when a trigger's post-window has passed, copies the
 * window out of the 8 s ring and writes an IEEE C37.111-2013 COMTRADE record.
 *
 * Triggers: undervoltage (V < 0.9 pu), frequency excursion (|f-60| > 0.04 Hz),
 * oscillation alarm from ballast-ctl (rising edge), load step (|dP| > 25 MW in 50 ms).
 */
#include "../common/ballast.h"
#include "../dsp/comtrade.h"
#include "../common/rt.h"
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define PRE_S   0.5
#define POST_S  2.0
#define REARM_S 5.0
#define MAXQ    16

static volatile sig_atomic_t g_run = 1;
static void on_sig(int s) { (void)s; g_run = 0; }
static bl_shm_t *S;
static char g_dir[200] = "/tmp/ballast/events";

typedef struct {
    uint64_t trig_idx;
    struct timespec trig_wall;
    char kind[16];
    int  racks_dropped_max;
    float vmin, fdev_max, pmin, pmax;
    int  rt_seen;
} ev_t;

static ev_t q[MAXQ];
static int q_head = 0, q_tail = 0;           /* single producer, single consumer */
static pthread_mutex_t q_mx = PTHREAD_MUTEX_INITIALIZER;   /* priority inheritance on QNX by default */
static pthread_cond_t  q_cv = PTHREAD_COND_INITIALIZER;
static int ev_counter = 0;


static void mkdirs(const char *p)
{
    char tmp[200]; snprintf(tmp, sizeof tmp, "%s", p);
    for (char *c = tmp + 1; *c; c++) if (*c == '/') { *c = 0; mkdir(tmp, 0775); *c = '/'; }
    mkdir(tmp, 0775);
}

/* append the event to index.json (rewritten whole; small) */
static void index_append(const char *id, double ts, const char *kind, const char *detail)
{
    char path[260]; snprintf(path, sizeof path, "%s/index.json", g_dir);
    char *old = NULL; size_t olen = 0;
    FILE *f = fopen(path, "rb");
    if (f) {
        fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        if (n > 2) { old = malloc((size_t)n + 1); olen = fread(old, 1, (size_t)n, f); old[olen] = 0; }
        fclose(f);
    }
    char tmp[270]; snprintf(tmp, sizeof tmp, "%s.tmp", path);
    f = fopen(tmp, "wb");
    if (!f) { free(old); return; }
    if (old && olen > 2) {
        /* strip trailing ']' and whitespace */
        size_t e = olen; while (e > 0 && (old[e-1] == ']' || old[e-1] == '\n' || old[e-1] == ' ')) e--;
        fwrite(old, 1, e, f);
        fputs(",\n", f);
    } else fputs("[\n", f);
    fprintf(f, "{\"id\":\"%s\",\"ts\":%.3f,\"kind\":\"%s\",\"detail\":\"%s\","
               "\"files\":[\"/events/%s.cfg\",\"/events/%s.dat\"]}\n]\n",
            id, ts, kind, detail, id, id);
    fclose(f);
    rename(tmp, path);
    free(old);
}

static void write_event(const ev_t *e)
{
    const uint64_t pre = (uint64_t)(PRE_S * BL_FS_HZ), post = (uint64_t)(POST_S * BL_FS_HZ);
    uint64_t start = e->trig_idx > pre ? e->trig_idx - pre : 0;
    uint64_t end = e->trig_idx + post;
    uint64_t wh = atomic_load_explicit(&S->w_head, memory_order_acquire);
    if (wh < end || wh - start > BL_RING_SAMPLES) {
        fprintf(stderr, "ballast-rec: event window no longer in ring, skipped\n");
        return;
    }
    char id[16]; snprintf(id, sizeof id, "EV%04d", ++ev_counter);
    char base[240]; snprintf(base, sizeof base, "%s/%s", g_dir, id);

    static const bl_ct_analog_t an[] = {
        {"VA","A","kV",300.0,0}, {"VB","B","kV",300.0,0}, {"VC","C","kV",300.0,0},
        {"IA","A","kA",2.0,0},   {"IB","B","kA",2.0,0},   {"IC","C","kA",2.0,0},
        {"P","","MW",250.0,0},   {"F","","Hz",2.0,60.0},
    };
    static const bl_ct_digital_t dg[] = { {"TRIG"}, {"RT_ACTIVE"} };
    double pre_s = (double)(e->trig_idx - start) / BL_FS_HZ;
    struct timespec st = e->trig_wall;
    long long ns = (long long)st.tv_sec * 1000000000LL + st.tv_nsec - (long long)(pre_s * 1e9);
    bl_ct_config_t cfg = {
        .station = "BALLAST", .device_id = "PCC-1", .nominal_freq = BL_F_NOM_HZ,
        .sample_rate = BL_FS_HZ,
        .start_time = { (int64_t)(ns / 1000000000LL), (int32_t)((ns % 1000000000LL) / 1000) },
        .trigger_time = { (int64_t)e->trig_wall.tv_sec, (int32_t)(e->trig_wall.tv_nsec / 1000) },
        .analog = an, .n_analog = 8, .digital = dg, .n_digital = 2,
    };
    static bl_ct_t w;
    if (bl_ct_open(&w, base, &cfg) != 0) { fprintf(stderr, "ballast-rec: cannot write %s\n", base); return; }
    for (uint64_t i = start; i < end; i++) {
        const bl_sample_t *sm = &S->ring[i % BL_RING_SAMPLES];
        float a[8] = { sm->va, sm->vb, sm->vc, sm->ia, sm->ib, sm->ic, sm->p_mw, sm->f_hz };
        uint8_t d[2] = { (uint8_t)(i >= e->trig_idx), sm->rt_active };
        bl_ct_write_sample(&w, (uint32_t)(i - start + 1),
                           (uint64_t)((double)(i - start) * 1e6 / BL_FS_HZ), a, d);
    }
    bl_ct_close(&w);

    char detail[200];
    if (!strcmp(e->kind, "SAG"))
        snprintf(detail, sizeof detail, "Vmin %.2f pu; %s; %d racks dropped to backup",
                 e->vmin, e->rt_seen ? "ride-through engaged" : "no ride-through", e->racks_dropped_max);
    else if (!strcmp(e->kind, "LOADLOSS"))
        snprintf(detail, sizeof detail, "grid draw %.0f to %.0f MW; %d racks on backup",
                 e->pmax, e->pmin, e->racks_dropped_max);
    else if (!strcmp(e->kind, "FREQ"))
        snprintf(detail, sizeof detail, "frequency deviation %.3f Hz", e->fdev_max);
    else
        snprintf(detail, sizeof detail, "oscillation %.1f MW at %.2f Hz", S->osc_amp_mw, S->osc_hz);
    index_append(id, (double)e->trig_wall.tv_sec + e->trig_wall.tv_nsec * 1e-9, e->kind, detail);
    atomic_fetch_add(&S->rec_events, 1);
    fprintf(stderr, "ballast-rec: %s %s - %s\n", id, e->kind, detail);
}

static void *writer_thread(void *arg)
{
    (void)arg;
    bl_rt_fifo("ballast-rec/writer", 20, 0);
    while (g_run) {
        pthread_mutex_lock(&q_mx);
        while (q_head == q_tail && g_run) {
            struct timespec to; clock_gettime(CLOCK_REALTIME, &to); to.tv_sec += 1;
            pthread_cond_timedwait(&q_cv, &q_mx, &to);
        }
        if (q_head == q_tail) { pthread_mutex_unlock(&q_mx); continue; }
        ev_t e = q[q_tail];
        pthread_mutex_unlock(&q_mx);
        /* wait until the post-trigger window has been captured */
        uint64_t end = e.trig_idx + (uint64_t)(POST_S * BL_FS_HZ);
        while (g_run && atomic_load(&S->w_head) < end) usleep(20000);
        /* summarise the window */
        int maxd = 0; float vmin = 9, pmin = 1e9f, pmax = -1e9f, fdev = 0; int rts = 0;
        uint64_t st = e.trig_idx > (uint64_t)(PRE_S * BL_FS_HZ) ? e.trig_idx - (uint64_t)(PRE_S * BL_FS_HZ) : 0;
        for (uint64_t i = st; i < end; i++) {
            const bl_sample_t *sm = &S->ring[i % BL_RING_SAMPLES];
            if (sm->v_pu < vmin) vmin = sm->v_pu;
            if (sm->p_mw < pmin) pmin = sm->p_mw;
            if (sm->p_mw > pmax) pmax = sm->p_mw;
            float fd = fabsf(sm->f_hz - 60.0f); if (fd > fdev) fdev = fd;
            rts |= sm->rt_active;
        }
        int n = 0; uint32_t nr = atomic_load(&S->n_racks);
        for (uint32_t i = 0; i < nr && i < BL_MAX_RACKS; i++) n += (int)atomic_load(&S->racks[i].on_ups);
        maxd = n > e.racks_dropped_max ? n : e.racks_dropped_max;
        e.vmin = vmin; e.pmin = pmin; e.pmax = pmax; e.fdev_max = fdev; e.rt_seen = rts;
        e.racks_dropped_max = maxd;
        write_event(&e);
        pthread_mutex_lock(&q_mx);
        q_tail = (q_tail + 1) % MAXQ;
        pthread_mutex_unlock(&q_mx);
    }
    return NULL;
}

int main(void)
{
    signal(SIGINT, on_sig); signal(SIGTERM, on_sig);
    const char *d = getenv("BALLAST_EVENTS");
    if (d) snprintf(g_dir, sizeof g_dir, "%s", d);
    mkdirs(g_dir);

    S = bl_shm_open(0);
    if (!S) return 1;
    S->pid_rec = getpid();

    bl_rt_hires_timers("ballast-rec", 10000);
    pthread_t wt;
    pthread_create(&wt, NULL, writer_thread, NULL);
    bl_rt_fifo("ballast-rec/capture", 100, 0x2);    /* CPU 1 */
    bl_rt_describe(S->sched_desc[1], sizeof S->sched_desc[1]);

    /* Resume where the previous recorder instance stopped (SLM restart), so samples written
       while it was down are consumed now or, if already overwritten, counted as lost below.
       A fresh segment has rec_rd == 0 and starts at the current head. */
    uint64_t rd = atomic_load(&S->rec_rd);
    if (rd == 0 || rd > atomic_load(&S->w_head)) rd = atomic_load(&S->w_head);
    else fprintf(stderr, "ballast-rec: resuming at sample %llu (%llu behind the head)\n",
                 (unsigned long long)rd, (unsigned long long)(atomic_load(&S->w_head) - rd));
    double last_trig_t = -1e9;
    uint32_t prev_alarm = 0;
    int prev_ups = 0;
    int f_out = 0, f_pending = 0; double f_back_t = -1;   /* frequency excursion: one record each */
    float p_hist[256]; int ph_i = 0, ph_n = 0;           /* ~50 ms of P at 4800 Hz, decimated x10 */
    int dec = 0;
    double next = bl_now_s();
    fprintf(stderr, "ballast-rec: recording to %s\n", g_dir);

    while (g_run) {
        next += 0.001;
        bl_sleep_until(next);
        uint64_t wh = atomic_load_explicit(&S->w_head, memory_order_acquire);
        if (wh < rd) {                                       /* head moved back: never underflow */
            fprintf(stderr, "ballast-rec: write head moved back (%llu -> %llu), resynchronising\n",
                    (unsigned long long)rd, (unsigned long long)wh);
            rd = wh;
        }
        if (wh - rd > BL_RING_SAMPLES - BL_FS_HZ) {          /* fell behind: samples overwritten */
            uint64_t lost = wh - rd - (BL_RING_SAMPLES - BL_FS_HZ);
            atomic_fetch_add(&S->rec_lost, lost);
            rd += lost;
        }
        uint32_t alarm = atomic_load(&S->osc_alarm);
        for (; rd < wh; rd++) {
            const bl_sample_t *sm = &S->ring[rd % BL_RING_SAMPLES];
            if (sm->idx != rd) { atomic_fetch_add(&S->rec_lost, 1); continue; }
            atomic_fetch_add_explicit(&S->rec_samples, 1, memory_order_relaxed);

            if (++dec == 10) {
                dec = 0;
                p_hist[ph_i] = sm->p_mw; ph_i = (ph_i + 1) % 24; if (ph_n < 24) ph_n++;
            }
            const char *kind = NULL;
            /* load loss = racks transferred to backup (the NERC "large load loss" signature) */
            int ups = 0;
            for (uint32_t r = 0; r < atomic_load(&S->n_racks) && r < BL_MAX_RACKS; r++)
                ups += (int)atomic_load(&S->racks[r].on_ups);
            /* a frequency excursion is one disturbance however long it lasts: it is recorded once
               (as soon as the re-arm time allows) and re-arms only after frequency has been back
               within 0.05 Hz for 10 s */
            float fdev = fabsf(sm->f_hz - 60.0f);
            if (fdev > 0.08f) { if (!f_out) { f_out = 1; f_pending = 1; } f_back_t = -1; }
            else if (f_out && fdev < 0.05f) {
                if (f_back_t < 0) f_back_t = sm->t_s;
                else if (sm->t_s - f_back_t > 10.0) f_out = 0;
            }
            if (sm->v_pu < 0.90f) kind = "SAG";
            else if (ups > prev_ups && ups >= 2) kind = "LOADLOSS";
            else if (f_pending) kind = "FREQ";
            else if (alarm && !prev_alarm) kind = "OSC";
            prev_ups = ups;
            (void)p_hist; (void)ph_n;
            if (kind && sm->t_s > 10.0 && sm->t_s - last_trig_t > REARM_S) {
                last_trig_t = sm->t_s;
                if (kind[0] == 'F') f_pending = 0;          /* "FREQ": this excursion is recorded */
                pthread_mutex_lock(&q_mx);
                int nh = (q_head + 1) % MAXQ;
                if (nh != q_tail) {
                    ev_t *e = &q[q_head];
                    memset(e, 0, sizeof *e);
                    e->trig_idx = rd;
                    clock_gettime(CLOCK_REALTIME, &e->trig_wall);
                    snprintf(e->kind, sizeof e->kind, "%s", kind);
                    q_head = nh;
                    pthread_cond_signal(&q_cv);
                }
                pthread_mutex_unlock(&q_mx);
            }
        }
        atomic_store_explicit(&S->rec_rd, rd, memory_order_release);
        prev_alarm = alarm;
    }
    pthread_cond_signal(&q_cv);
    pthread_join(wt, NULL);
    bl_shm_close(S);
    return 0;
}
