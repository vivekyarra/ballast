#include "test_util.h"
#include "dsp.h"

#define PI 3.14159265358979323846
#define FS 4800.0
#define VNOM (230.0 / 1.7320508075688772)   /* kV phase-to-neutral RMS */

typedef struct { double th; } gen_t;
/* advance phase continuously at f; pu per phase */
static void gen(gen_t *g, double f, double pa, double pb, double pc, double *a, double *b, double *c)
{
    double k = VNOM * sqrt(2.0);
    *a = k * pa * cos(g->th);
    *b = k * pb * cos(g->th - 2 * PI / 3);
    *c = k * pc * cos(g->th + 2 * PI / 3);
    g->th += 2 * PI * f / FS;
}

int main(void)
{
    bl_3ph_t e; gen_t g; double a, b, c;

    /* 1. steady state */
    bl_3ph_init(&e, FS, 60.0, VNOM); g.th = 0.4;
    double maxv = 0, maxf = 0;
    for (int i = 0; i < 4800; i++) {
        gen(&g, 60.0, 1, 1, 1, &a, &b, &c); bl_3ph_step(&e, a, b, c);
        if (i >= 480) { maxv = fmax(maxv, fabs(e.v_pu - 1.0)); maxf = fmax(maxf, fabs(e.f_hz - 60.0)); }
    }
    CHECK("valid flag set", e.valid);
    CHECK_NEAR("steady v_pu worst error", maxv, 0.0, 0.005);
    CHECK_NEAR("steady f worst error (Hz)", maxf, 0.0, 0.005);
    CHECK_NEAR("steady negative-seq", e.v_neg_pu, 0.0, 0.002);

    /* 2. +/-0.5 Hz steady tracking */
    double offs[2] = {0.5, -0.5};
    for (int k = 0; k < 2; k++) {
        bl_3ph_init(&e, FS, 60.0, VNOM); g.th = 1.0;
        maxf = 0; maxv = 0;
        for (int i = 0; i < 4800; i++) {
            gen(&g, 60.0 + offs[k], 1, 1, 1, &a, &b, &c); bl_3ph_step(&e, a, b, c);
            if (i >= 960) { maxf = fmax(maxf, fabs(e.f_hz - (60.0 + offs[k]))); maxv = fmax(maxv, fabs(e.v_pu - 1.0)); }
        }
        char nm[64];
        snprintf(nm, sizeof nm, "track %+.1f Hz: worst f error", offs[k]);
        CHECK_NEAR(nm, maxf, 0.0, 0.005);
        snprintf(nm, sizeof nm, "track %+.1f Hz: worst v error", offs[k]);
        CHECK_NEAR(nm, maxv, 0.0, 0.005);
    }

    /* 3. frequency step to 59.8 Hz at t = 0.5 s; must read 59.8 +/- 0.01 within 0.2 s */
    bl_3ph_init(&e, FS, 60.0, VNOM); g.th = 0.0;
    int i0 = 2400, i1 = i0 + 960;      /* 0.2 s after step */
    maxf = 0; maxv = 0;
    double f_at = 0;
    for (int i = 0; i < i0 + 4800; i++) {
        gen(&g, i < i0 ? 60.0 : 59.8, 1, 1, 1, &a, &b, &c); bl_3ph_step(&e, a, b, c);
        if (i == i1) f_at = e.f_hz;
        if (i >= i1) maxf = fmax(maxf, fabs(e.f_hz - 59.8));
        if (i >= i0 + 160) maxv = fmax(maxv, fabs(e.v_pu - 1.0));
    }
    CHECK_NEAR("freq step: f at +0.2 s", f_at, 59.8, 0.01);
    CHECK_NEAR("freq step: worst error after +0.2 s", maxf, 0.0, 0.01);
    CHECK_NEAR("freq step: v stays 1.0", maxv, 0.0, 0.01);

    /* 4. balanced sag to 0.7 pu: reads 0.7 +/- 0.01 within 2 cycles (160 samples) */
    bl_3ph_init(&e, FS, 60.0, VNOM); g.th = 0.0;
    i0 = 2403;  /* mid-cycle */
    maxv = 0; maxf = 0;
    double v_at = 0;
    for (int i = 0; i < i0 + 4800; i++) {
        double p = i < i0 ? 1.0 : 0.7;
        gen(&g, 60.0, p, p, p, &a, &b, &c); bl_3ph_step(&e, a, b, c);
        if (i == i0 + 159) v_at = e.v_pu;
        if (i >= i0 + 159) maxv = fmax(maxv, fabs(e.v_pu - 0.7));
        if (i >= i0 + 480) maxf = fmax(maxf, fabs(e.f_hz - 60.0));
    }
    CHECK_NEAR("sag: v_pu at 2 cycles", v_at, 0.7, 0.01);
    CHECK_NEAR("sag: worst v error after 2 cycles", maxv, 0.0, 0.01);
    CHECK_NEAR("sag: f recovers to 60 (after 0.1 s)", maxf, 0.0, 0.01);

    /* 5. single-phase sag (phase A to 0.7): V1 = 0.9, V2 = 0.1, f unaffected */
    bl_3ph_init(&e, FS, 60.0, VNOM); g.th = 0.0;
    maxv = 0; maxf = 0; double maxn = 0;
    for (int i = 0; i < 4800; i++) {
        gen(&g, 60.0, i < 1200 ? 1.0 : 0.7, 1, 1, &a, &b, &c); bl_3ph_step(&e, a, b, c);
        if (i >= 1200 + 160) {
            maxv = fmax(maxv, fabs(e.v_pu - 0.9));
            maxn = fmax(maxn, fabs(e.v_neg_pu - 0.1));
        }
        if (i >= 1200 + 480) maxf = fmax(maxf, fabs(e.f_hz - 60.0));
    }
    CHECK_NEAR("1-ph sag: v_pos = 0.9", maxv, 0.0, 0.01);
    CHECK_NEAR("1-ph sag: v_neg = 0.1", maxn, 0.0, 0.01);
    CHECK_NEAR("1-ph sag: f", maxf, 0.0, 0.01);
    CHECK_NEAR("1-ph sag: phase A mag", e.mag_pu[0], 0.7, 0.01);
    CHECK_NEAR("1-ph sag: phase B mag", e.mag_pu[1], 1.0, 0.01);

    /* 6. init argument validation */
    CHECK("init rejects non-integer samples/cycle", bl_3ph_init(&e, 4801.0, 60.0, VNOM) == -1);

    printf("%s\n", g_fail ? "test_3ph: FAILED" : "test_3ph: all passed");
    return g_fail != 0;
}
