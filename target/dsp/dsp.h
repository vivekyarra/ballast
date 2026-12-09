/*
 * dsp.h - portable C11 DSP primitives for Ballast (libc + libm only).
 * No dynamic allocation; every per-sample function is deterministic and O(1)
 * (bl_3ph_step is O(N) with N = samples per cycle, N <= BL_3PH_MAXN).
 */
#ifndef BALLAST_DSP_H
#define BALLAST_DSP_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- first-order IIR filters (bilinear-free, matched RC discretisation) ---- */
typedef struct { double a, y; int primed; } bl_lp1_t;
typedef struct { double a, y, x1; int primed; } bl_hp1_t;

void   bl_lp1_init(bl_lp1_t *f, double fc_hz, double fs_hz);
double bl_lp1_step(bl_lp1_t *f, double x);   /* first sample primes state to x */
void   bl_hp1_init(bl_hp1_t *f, double fc_hz, double fs_hz);
double bl_hp1_step(bl_hp1_t *f, double x);   /* first sample outputs 0 */

/* ---- spectrum (Goertzel bank, Hann window) ---- */
/* Single-sided amplitude (same units as x) at f0 + k*df, k = 0..nbins-1.
 * Mean is removed first. A sinusoid of amplitude A exactly on a bin reads A.
 * Cost O(n * nbins), no allocation. */
void bl_spec_bank(const float *x, size_t n, double fs, double f0, double df,
                  int nbins, float *amp_out);

/* Dominant bin with parabolic (log-domain when possible) interpolation.
 * Returns 1 and fills f_peak/a_peak on success, 0 if nbins < 1 or all bins zero. */
int bl_spec_peak(const float *amp, int nbins, double f0, double df,
                 double *f_peak, double *a_peak);

/* ---- streaming 3-phase measurements ---- */
#define BL_3PH_MAXN 256   /* max samples per nominal cycle */

typedef struct {
    /* outputs (valid when .valid != 0) */
    double v_pu;      /* positive-sequence magnitude, per unit */
    double v_neg_pu;  /* negative-sequence magnitude, per unit */
    double f_hz;      /* frequency, Hz */
    double theta;     /* positive-sequence phase angle at the current sample, rad (-pi..pi) */
    double mag_pu[3]; /* per-phase fundamental magnitude, per unit */
    int    valid;     /* 1 once the window and frequency filter are filled */
    /* internal state */
    int    n, lag, head;
    long   count;
    double fs, f_nom, vpk_nom, alpha;
    double cr[BL_3PH_MAXN], ci[BL_3PH_MAXN];   /* e^{+j 2 pi m / N} */
    double buf[3][BL_3PH_MAXN];
    double hr[BL_3PH_MAXN / 2 + 1], hi[BL_3PH_MAXN / 2 + 1]; /* V1 history */
    double qr, qi;    /* smoothed V1[n]*conj(V1[n-lag]) */
    int    qprimed;
} bl_3ph_t;

/* vnom_kv_ph_rms: nominal phase-to-neutral RMS kV (230/sqrt(3) = 132.79).
 * Inputs to step() are instantaneous kV; 1.0 pu = vnom*sqrt(2) peak.
 * Returns 0 on success, -1 if fs/f_nom is not an integer in [4, BL_3PH_MAXN]. */
int  bl_3ph_init(bl_3ph_t *e, double fs_hz, double f_nom_hz, double vnom_kv_ph_rms);
void bl_3ph_step(bl_3ph_t *e, double va, double vb, double vc);

/* ---- sliding-cycle RMS ---- */
typedef struct {
    int n, head, filled, since_resum;
    double sum, rms;
    double sq[BL_3PH_MAXN];
} bl_rms_t;

int    bl_rms_init(bl_rms_t *r, int samples_per_cycle);  /* 0 ok, -1 bad n */
double bl_rms_step(bl_rms_t *r, double x);  /* RMS over last n samples (partial window until filled) */

#ifdef __cplusplus
}
#endif
#endif
