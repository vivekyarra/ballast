/*
 * ballast-pmu - IEEE C37.118.2-2011 synchrophasor (PMU) data stream over TCP.
 *
 * Attaches to the shared memory (never writes to it), consumes the 4800 Hz waveform ring in
 * sample order, estimates phasors with a one-cycle (80-sample) DFT aligned to the 60 Hz nominal
 * (reference = cos(2*pi*60*t), t = idx/4800 s of plant time), and serves frames to TCP clients
 * (default port 4712). Single poll()-based thread, every socket non-blocking: a slow or dead
 * client can only lose its own frames, it can never delay the estimator or other clients.
 *
 * Time: frames are stamped with CLOCK_REALTIME aligned to frame boundaries. The host clock is
 * NOT GPS/UTC disciplined by this program, so STAT reports "not synchronised" (bit 13) and
 * "unlocked > 1000 s" (bits 5-4 = 11). See docs/PROTOCOL.md, "Synchrophasor output".
 *
 * Usage: ballast-pmu [-p port] [-i idcode] [-r 10|30|60] [-a] [-V 1|2]
 */
#include "../common/ballast.h"
#include "../common/rt.h"
#include "../common/ctlmsg.h"
#include <complex.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* the Python test reads the ring straight from /dev/shm/ballast with these offsets */
_Static_assert(offsetof(bl_shm_t, ring) == 16, "ring offset");
_Static_assert(sizeof(bl_sample_t) == 64, "sample size");
_Static_assert(offsetof(bl_sample_t, va) == 16 && offsetof(bl_sample_t, p_mw) == 40 &&
               offsetof(bl_sample_t, f_hz) == 44 && offsetof(bl_sample_t, v_pu) == 48, "sample fields");

#define MAX_CLIENTS   8
#define RXBUF         256
#define TXBUF         32768
#define TX_DATA_LIMIT 16384          /* data frames are dropped for a client above this backlog */
#define N             80             /* samples per nominal cycle */
#define NPH           5              /* VA VB VC V1 I1 */
#define FRAME_MAX     1024
#define TIME_BASE     1000000u
#define STN_NAME      "BALLAST PCC"

/* frame types (SYNC bits 6-4) */
enum { T_DATA = 0, T_HDR = 1, T_CFG1 = 2, T_CFG2 = 3, T_CMD = 4 };
/* STAT word */
#define STAT_SYNC_ERR   0x2000       /* bit 13: PMU not synchronised with UTC */
#define STAT_UNLOCKED   0x0030       /* bits 5-4 = 11: unlocked for > 1000 s */
#define STAT_BAD        0xC000       /* bit 15 data invalid + bit 14 PMU error */

static volatile sig_atomic_t g_run = 1;
static void on_sig(int s) { (void)s; g_run = 0; }

static int g_port = 4712, g_id = 1, g_rate = 30, g_auto = 0, g_ver = 2;
static const bl_shm_t *S;

/* ------------------------------------------------------------------ wire helpers */
static void p16(uint8_t *b, unsigned v) { b[0] = (uint8_t)(v >> 8); b[1] = (uint8_t)v; }
static void p32(uint8_t *b, uint32_t v) { p16(b, v >> 16); p16(b + 2, v & 0xFFFF); }
static void pf(uint8_t *b, float f) { uint32_t u; memcpy(&u, &f, 4); p32(b, u); }
static unsigned g16(const uint8_t *b) { return ((unsigned)b[0] << 8) | b[1]; }

/* CRC-CCITT: poly 0x1021, init 0xFFFF, no reflection, no final xor */
static uint16_t crc16(const uint8_t *d, size_t n)
{
    uint16_t c = 0xFFFF;
    while (n--) {
        c ^= (uint16_t)((uint16_t)*d++ << 8);
        for (int i = 0; i < 8; i++) c = (c & 0x8000) ? (uint16_t)((c << 1) ^ 0x1021) : (uint16_t)(c << 1);
    }
    return c;
}

typedef struct { uint32_t soc, frac; } stamp_t;   /* frac: 24-bit count of 1/TIME_BASE s; quality byte = 0 */

static size_t put_hdr(uint8_t *b, int type, size_t size, stamp_t t)
{
    p16(b, 0xAA00u | ((unsigned)type << 4) | (unsigned)g_ver);
    p16(b + 2, (unsigned)size);
    p16(b + 4, (unsigned)g_id);
    p32(b + 6, t.soc);
    p32(b + 10, t.frac & 0x00FFFFFFu);   /* time quality 0 (see docs) */
    return 14;
}
static size_t finish(uint8_t *b, size_t len)
{
    p16(b + len, crc16(b, len));
    return len + 2;
}

static stamp_t stamp_now(void)
{
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    stamp_t t = { (uint32_t)ts.tv_sec, (uint32_t)(ts.tv_nsec / 1000) };
    return t;
}

/* ------------------------------------------------------------------ CFG-2 / HDR */
static const char *PH_NAMES[NPH] = { "VA", "VB", "VC", "V1", "I1" };
static const char *DIG_NAMES[16] = {
    "RT_ACTIVE", "OSC_ALARM", "MODE_ACTIVE", "SPARE03", "SPARE04", "SPARE05", "SPARE06", "SPARE07",
    "SPARE08", "SPARE09", "SPARE10", "SPARE11", "SPARE12", "SPARE13", "SPARE14", "SPARE15" };

static void put_name(uint8_t *b, const char *s)
{
    size_t n = strlen(s);
    memset(b, ' ', 16);
    memcpy(b, s, n > 16 ? 16 : n);
}

/* type = T_CFG1 or T_CFG2 (identical body) */
static size_t build_cfg(uint8_t *b, int type, stamp_t t)
{
    size_t o = put_hdr(b, type, 0, t);
    p32(b + o, TIME_BASE); o += 4;              /* flags byte 0, TIME_BASE 24 bit */
    p16(b + o, 1); o += 2;                      /* NUM_PMU */
    put_name(b + o, STN_NAME); o += 16;
    p16(b + o, (unsigned)g_id); o += 2;
    p16(b + o, 0x000F); o += 2;                 /* FORMAT: bit0 FREQ float, bit1 analog float, bit2 phasor float, bit3 polar */
    p16(b + o, NPH); o += 2;
    p16(b + o, 1); o += 2;                      /* ANNMR */
    p16(b + o, 1); o += 2;                      /* DGNMR */
    for (int i = 0; i < NPH; i++) { put_name(b + o, PH_NAMES[i]); o += 16; }
    put_name(b + o, "P_MW"); o += 16;
    for (int i = 0; i < 16; i++) { put_name(b + o, DIG_NAMES[i]); o += 16; }
    for (int i = 0; i < NPH; i++) {             /* PHUNIT: type (0 V, 1 A) + 24-bit factor (unused for float) */
        p32(b + o, ((uint32_t)(i == 4 ? 1 : 0) << 24) | 1u); o += 4;
    }
    p32(b + o, 1u); o += 4;                     /* ANUNIT: type 0 (single point-on-wave), factor unused (float) */
    p16(b + o, 0x0000); p16(b + o + 2, 0x0007); o += 4;   /* DIGUNIT: normal state mask, valid-bits mask */
    p16(b + o, 0); o += 2;                      /* FNOM: bit0 = 0 -> 60 Hz */
    p16(b + o, 1); o += 2;                      /* CFGCNT */
    p16(b + o, (unsigned)g_rate); o += 2;       /* DATA_RATE */
    p16(b + 2, (unsigned)(o + 2));
    return finish(b, o);
}

static size_t build_hdr(uint8_t *b, stamp_t t)
{
    static const char txt[] =
        "BALLAST PCC synchrophasor stream. Phasors: one-cycle DFT of the simulated PCC waveform, "
        "RMS, angle vs cos(2*pi*60*t) of plant time. FREQ in Hz (float), DFREQ in Hz/s. "
        "Time source: host CLOCK_REALTIME, not GPS/UTC disciplined (STAT bit 13 set). Prototype, not certified.";
    size_t o = put_hdr(b, T_HDR, 0, t);
    memcpy(b + o, txt, sizeof txt - 1); o += sizeof txt - 1;
    p16(b + 2, (unsigned)(o + 2));
    return finish(b, o);
}

/* ------------------------------------------------------------------ estimation */
static double c_re[N], c_im[N];             /* e^{-j 2 pi k / N} */

static void tables(void)
{
    for (int k = 0; k < N; k++) {
        c_re[k] = cos(2.0 * M_PI * k / N);
        c_im[k] = -sin(2.0 * M_PI * k / N);
    }
}

/* One-cycle DFT over samples e-79..e of channels 0..nch-1 (va vb vc ia ib ic).
 * out = RMS phasor, volts / amps. Returns 0, or -1 if any sample is not (yet / still) in the ring. */
static int dft(uint64_t e, int nch, double complex *out)
{
    double sr[6] = {0}, si[6] = {0};
    if (e < N - 1) return -1;
    for (int k = 0; k < N; k++) {
        uint64_t n = e - (N - 1) + (uint64_t)k;
        const bl_sample_t *s = &S->ring[n % BL_RING_SAMPLES];
        if (s->idx != n) return -1;
        float x[6] = { s->va, s->vb, s->vc, s->ia, s->ib, s->ic };
        unsigned m = (unsigned)(n % N);
        for (int c = 0; c < nch; c++) { sr[c] += x[c] * c_re[m]; si[c] += x[c] * c_im[m]; }
    }
    const double sc = 1000.0 * sqrt(2.0) / N;       /* kV,kA -> V,A; peak -> RMS */
    for (int c = 0; c < nch; c++) out[c] = sc * (sr[c] + I * si[c]);
    return 0;
}

static double complex seq1(double complex a, double complex b, double complex c)
{
    static const double complex al = -0.5 + 0.86602540378443864676 * I;
    return (a + al * b + al * al * c) / 3.0;
}

/* positive-sequence voltage phasor at window end e */
static int v1_at(uint64_t e, double complex *v1)
{
    double complex p[6];
    if (dft(e, 3, p)) return -1;
    *v1 = seq1(p[0], p[1], p[2]);
    return 0;
}

/* frequency (Hz) centred on sample e: V1 phase advance over one cycle, windows ending e-40 and e+40 */
static int freq_at(uint64_t e, double *f)
{
    double complex a, b;
    if (e < 40 || v1_at(e - 40, &a) || v1_at(e + 40, &b)) return -1;
    double d = carg(b * conj(a));                   /* phase advance over 80 samples, wrapped */
    *f = BL_F_NOM_HZ + d * BL_F_NOM_HZ / (2.0 * M_PI);
    return 0;
}

typedef struct {
    int    ok;
    double mag[NPH], ang[NPH];
    double f, rocof, p_mw;
    unsigned dig;
} est_t;

/* Estimate for the frame centred on sample position e (window ends at e + 40 .. needs head > e + 80). */
static void estimate(uint64_t e, est_t *r)
{
    memset(r, 0, sizeof *r);
    double complex p[6];
    double f0, fp;
    if (dft(e, 6, p)) return;
    double complex ph[NPH] = { p[0], p[1], p[2], seq1(p[0], p[1], p[2]), seq1(p[3], p[4], p[5]) };
    if (freq_at(e, &f0) || freq_at(e - 480, &fp)) return;
    for (int i = 0; i < NPH; i++) { r->mag[i] = cabs(ph[i]); r->ang[i] = carg(ph[i]); }
    r->f = f0;
    r->rocof = (f0 - fp) / 0.1;                     /* 480 samples = 100 ms; centred 50 ms before the frame */
    double ps = 0;
    for (int k = 0; k < N; k++) ps += S->ring[(e - (N - 1) + (uint64_t)k) % BL_RING_SAMPLES].p_mw;
    r->p_mw = ps / N;
    const bl_sample_t *s = &S->ring[e % BL_RING_SAMPLES];
    r->dig = (s->rt_active ? 1u : 0u) | (atomic_load(&S->osc_alarm) ? 2u : 0u) |
             (atomic_load(&S->mode) == BL_MODE_ACTIVE ? 4u : 0u);
    r->ok = 1;
}

static size_t build_data(uint8_t *b, stamp_t t, const est_t *r)
{
    size_t o = put_hdr(b, T_DATA, 72, t);
    p16(b + o, r->ok ? (STAT_SYNC_ERR | STAT_UNLOCKED) : (STAT_BAD | STAT_SYNC_ERR | STAT_UNLOCKED)); o += 2;
    for (int i = 0; i < NPH; i++) {
        pf(b + o, r->ok ? (float)r->mag[i] : NAN);
        pf(b + o + 4, r->ok ? (float)r->ang[i] : NAN);
        o += 8;
    }
    pf(b + o, r->ok ? (float)r->f : NAN); o += 4;           /* FREQ: actual Hz (float format) */
    pf(b + o, r->ok ? (float)r->rocof : NAN); o += 4;       /* DFREQ: Hz/s */
    pf(b + o, r->ok ? (float)r->p_mw : NAN); o += 4;        /* analog P_MW */
    p16(b + o, r->ok ? r->dig : 0); o += 2;
    return finish(b, o);
}

/* ------------------------------------------------------------------ clients */
typedef struct {
    int fd, on;
    size_t rx_n, tx_n;
    uint8_t rx[RXBUF];
    uint8_t tx[TXBUF];
    unsigned long dropped;
} client_t;
static client_t C[MAX_CLIENTS];
static unsigned long g_frames, g_dropped;

static void client_close(client_t *c)
{
    if (c->fd >= 0) close(c->fd);
    fprintf(stderr, "ballast-pmu: client closed (dropped %lu frames)\n", c->dropped);
    c->fd = -1; c->on = 0; c->rx_n = c->tx_n = 0;
}

static void client_flush(client_t *c)
{
    while (c->fd >= 0 && c->tx_n) {
        int fl = 0;
#ifdef MSG_NOSIGNAL
        fl = MSG_NOSIGNAL;
#endif
        ssize_t w = send(c->fd, c->tx, c->tx_n, fl);
        if (w > 0) {
            memmove(c->tx, c->tx + w, c->tx_n - (size_t)w);
            c->tx_n -= (size_t)w;
        } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else {
            client_close(c);
            return;
        }
    }
}

/* data: droppable when the client is backed up; otherwise (command responses) must fit or the client is closed */
static void client_queue(client_t *c, const uint8_t *f, size_t n, int is_data)
{
    if (c->fd < 0) return;
    if (is_data ? (c->tx_n + n > TX_DATA_LIMIT) : (c->tx_n + n > TXBUF)) {
        if (is_data) { c->dropped++; g_dropped++; } else client_close(c);
        return;
    }
    memcpy(c->tx + c->tx_n, f, n);
    c->tx_n += n;
    client_flush(c);
}

static void handle_cmd(client_t *c, unsigned cmd)
{
    uint8_t b[FRAME_MAX];
    stamp_t t = stamp_now();
    switch (cmd) {
    case 1: c->on = 0; fprintf(stderr, "ballast-pmu: client: transmission off\n"); break;
    case 2: c->on = 1; fprintf(stderr, "ballast-pmu: client: transmission on\n"); break;
    case 3: client_queue(c, b, build_hdr(b, t), 0); break;
    case 4: client_queue(c, b, build_cfg(b, T_CFG1, t), 0); break;
    case 5: client_queue(c, b, build_cfg(b, T_CFG2, t), 0); break;
    default: fprintf(stderr, "ballast-pmu: unsupported command 0x%04X ignored\n", cmd); break;
    }
}

/* Parse CMD frames out of c->rx. Resynchronises byte-wise on garbage or CRC errors. */
static void client_parse(client_t *c)
{
    size_t pos = 0;
    while (c->fd >= 0 && c->rx_n - pos >= 4) {
        const uint8_t *p = c->rx + pos;
        if (p[0] != 0xAA) { pos++; continue; }
        size_t sz = g16(p + 2);
        if (sz < 18 || sz > RXBUF) { pos++; continue; }
        if (c->rx_n - pos < sz) break;
        if (crc16(p, sz - 2) != g16(p + sz - 2)) { pos++; continue; }
        if (((p[1] >> 4) & 7) == T_CMD && g16(p + 4) == (unsigned)g_id) handle_cmd(c, g16(p + 14));
        pos += sz;
    }
    if (c->fd < 0) return;
    memmove(c->rx, c->rx + pos, c->rx_n - pos);
    c->rx_n -= pos;
}

static void client_read(client_t *c)
{
    ssize_t r = recv(c->fd, c->rx + c->rx_n, RXBUF - c->rx_n, 0);
    if (r > 0) { c->rx_n += (size_t)r; client_parse(c); }
    else if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) client_close(c);
    if (c->fd >= 0 && c->rx_n == RXBUF) c->rx_n = 0;      /* full buffer with no valid frame: discard */
}

static void accept_client(int lfd)
{
    int fd = accept(lfd, NULL, NULL);
    if (fd < 0) return;
    int slot = -1;
    for (int i = 0; i < MAX_CLIENTS; i++) if (C[i].fd < 0) { slot = i; break; }
    if (slot < 0) { close(fd); fprintf(stderr, "ballast-pmu: too many clients, refused\n"); return; }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    memset(&C[slot], 0, sizeof C[slot]);
    C[slot].fd = fd;
    C[slot].on = g_auto;
    fprintf(stderr, "ballast-pmu: client connected (slot %d, transmission %s)\n", slot, g_auto ? "on" : "off");
}

/* ------------------------------------------------------------------ main */
static double mono_s(void) { return bl_now_s(); }
static double real_s(void)
{
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

int main(int argc, char **argv)
{
    int opt;
    while ((opt = getopt(argc, argv, "p:i:r:aV:h")) != -1) {
        switch (opt) {
        case 'p': g_port = atoi(optarg); break;
        case 'i': g_id = atoi(optarg); break;
        case 'r': g_rate = atoi(optarg); break;
        case 'a': g_auto = 1; break;
        case 'V': g_ver = atoi(optarg); break;
        default:
            fprintf(stderr, "usage: %s [-p port] [-i idcode 1..65534] [-r 10|30|60] [-a autostart] [-V sync version 1|2]\n", argv[0]);
            return opt == 'h' ? 0 : 2;
        }
    }
    if (g_rate != 10 && g_rate != 30 && g_rate != 60) { fprintf(stderr, "ballast-pmu: -r must be 10, 30 or 60\n"); return 2; }
    if (g_id < 1 || g_id > 65534 || g_port < 1 || g_port > 65535 || (g_ver != 1 && g_ver != 2)) {
        fprintf(stderr, "ballast-pmu: bad -i / -p / -V value\n"); return 2;
    }

    signal(SIGINT, on_sig); signal(SIGTERM, on_sig); signal(SIGPIPE, SIG_IGN);
    tables();
    S = bl_shm_open(0);
    if (!S) return 1;
    {   /* least privilege: this network-facing, read-only server must not be able to command
           the controller. Report whether the system (QNX security policy) lets it try. */
        int pr = bl_ctl_probe();
        ((bl_shm_t *)S)->pmu_ctl_probe = pr;     /* the one field this reader publishes */
        fprintf(stderr, "ballast-pmu: controller command channel %s\n",
                pr == 0 ? "OPENABLE (no security policy restricts this process)" :
                pr == ENOSYS ? "not applicable (not QNX)" : strerror(pr));
    }
    bl_rt_hires_timers("ballast-pmu", 10000);
    bl_rt_fifo("ballast-pmu", 20, 0);

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in sa; memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(INADDR_ANY); sa.sin_port = htons((uint16_t)g_port);
    if (bind(lfd, (struct sockaddr *)&sa, sizeof sa) < 0 || listen(lfd, 8) < 0) { perror("bind/listen"); return 1; }
    fcntl(lfd, F_SETFL, fcntl(lfd, F_GETFL, 0) | O_NONBLOCK);
    for (int i = 0; i < MAX_CLIENTS; i++) C[i].fd = -1;
    fprintf(stderr, "ballast-pmu: IDCODE %d, %d frames/s, port %d, auto-start %s, SYNC version %d\n",
            g_id, g_rate, g_port, g_auto ? "yes" : "no", g_ver);

    /* frame schedule: wall-clock boundaries k/rate within each second */
    double r0 = real_s() + 0.05;
    uint32_t fr_sec = (uint32_t)r0;
    int fr_k = (int)ceil((r0 - (double)fr_sec) * g_rate);
    if (fr_k >= g_rate) { fr_sec++; fr_k = 0; }

    /* plant sample index <-> monotonic time: t_mono(idx) = off + idx/4800 (off = min observed lateness) */
    double off = 0; int off_ok = 0;
    uint64_t last_head = 0, consumed = 0;
    double last_off_t = mono_s(), last_stat = last_off_t;
    unsigned long invalid = 0;

    while (g_run) {
        double now = mono_s();
        uint64_t head = atomic_load_explicit(&S->w_head, memory_order_acquire);

        /* consume new samples in order: track the head, detect restarts / overruns */
        if (head < last_head) { off_ok = 0; last_head = 0; }
        if (head > last_head) {
            consumed += head - last_head;
            double obs = now - (double)(head - 1) / BL_FS_HZ;
            if (!off_ok || obs < off) { off = obs; off_ok = 1; }
            else off += 1e-5 * (now - last_off_t);          /* slow leak so a one-off low outlier decays */
            last_head = head;
        }
        last_off_t = now;

        /* emit every frame that is ready */
        int any_on = 0;
        for (int i = 0; i < MAX_CLIENTS; i++) if (C[i].fd >= 0 && C[i].on) any_on = 1;
        int wait_ms = 20;
        for (int guard = 0; guard < 64; guard++) {
            double t_real = (double)fr_sec + (double)fr_k / g_rate;
            double t_mono = t_real - (real_s() - mono_s());
            double age = mono_s() - t_mono;
            int emit = 0; est_t est; est.ok = 0;
            if (age > 1.0) {                                 /* we were stalled: skip to the present */
                double r = real_s() + 0.02;
                fr_sec = (uint32_t)r;
                fr_k = (int)ceil((r - (double)fr_sec) * g_rate);
                if (fr_k >= g_rate) { fr_sec++; fr_k = 0; }
                break;
            }
            if (off_ok && head > 0) {
                double s_t = (t_mono - off) * BL_FS_HZ;      /* sample position of the frame time */
                if (s_t >= 0) {
                    uint64_t e = (uint64_t)llround(s_t + 0.5 * (N - 1));   /* window centred on s_t */
                    if (head > e + 40 + 1) {
                        emit = 1;
                        if (any_on) estimate(e, &est);
                    } else {
                        double need = ((double)(e + 42) - (double)head) / BL_FS_HZ;
                        wait_ms = (int)ceil(need * 1000.0);
                    }
                }
            }
            if (!emit && age > 0.25) emit = 1;               /* plant stalled / absent: invalid frames, stream keeps its cadence */
            if (!emit) break;

            if (any_on) {
                uint8_t f[FRAME_MAX];
                stamp_t st = { fr_sec, (uint32_t)(((uint64_t)fr_k * TIME_BASE + (uint64_t)g_rate / 2) / (uint64_t)g_rate) };
                size_t n = build_data(f, st, &est);
                if (!est.ok) invalid++;
                for (int i = 0; i < MAX_CLIENTS; i++) if (C[i].fd >= 0 && C[i].on) client_queue(&C[i], f, n, 1);
                g_frames++;
            }
            if (++fr_k >= g_rate) { fr_k = 0; fr_sec++; }
        }

        /* sleep until the next frame is expected to be ready, or socket activity */
        {
            double t_real = (double)fr_sec + (double)fr_k / g_rate;
            double t_mono = t_real - (real_s() - mono_s());
            double until = t_mono + 0.0185 - mono_s();      /* frame time + 40 samples + margin */
            int ms = (int)ceil(until * 1000.0);
            if (ms < wait_ms) wait_ms = ms;
            if (wait_ms < 1) wait_ms = 1;
            if (wait_ms > 20) wait_ms = 20;
        }

        struct pollfd pf_[MAX_CLIENTS + 1];
        int idx_of[MAX_CLIENTS + 1], np = 0;
        pf_[np].fd = lfd; pf_[np].events = POLLIN; idx_of[np++] = -1;
        for (int i = 0; i < MAX_CLIENTS; i++) if (C[i].fd >= 0) {
            pf_[np].fd = C[i].fd;
            pf_[np].events = (short)(POLLIN | (C[i].tx_n ? POLLOUT : 0));
            idx_of[np++] = i;
        }
        int pr = poll(pf_, (nfds_t)np, wait_ms);
        if (pr > 0) {
            for (int k = 0; k < np; k++) {
                if (!pf_[k].revents) continue;
                if (idx_of[k] < 0) { accept_client(lfd); continue; }
                client_t *c = &C[idx_of[k]];
                if (pf_[k].revents & (POLLERR | POLLNVAL)) { client_close(c); continue; }
                if (pf_[k].revents & POLLOUT) client_flush(c);
                if (c->fd >= 0 && (pf_[k].revents & (POLLIN | POLLHUP))) client_read(c);
            }
        }

        if (now - last_stat > 30.0) {
            last_stat = now;
            fprintf(stderr, "ballast-pmu: %lu frames (%lu invalid), %lu dropped, %llu samples seen\n",
                    g_frames, invalid, g_dropped, (unsigned long long)consumed);
        }
    }
    for (int i = 0; i < MAX_CLIENTS; i++) if (C[i].fd >= 0) close(C[i].fd);
    close(lfd);
    bl_shm_close((bl_shm_t *)S);
    fprintf(stderr, "ballast-pmu: stopped\n");
    return 0;
}
