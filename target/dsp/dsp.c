#include "dsp.h"
#include <math.h>
#include <string.h>

#define TWO_PI 6.283185307179586476925286766559

/* ------------------------------------------------------------ filters */
void bl_lp1_init(bl_lp1_t *f, double fc, double fs)
{
    double dt = 1.0 / fs, rc = 1.0 / (TWO_PI * fc);
    f->a = dt / (rc + dt);
    f->y = 0.0;
    f->primed = 0;
}

double bl_lp1_step(bl_lp1_t *f, double x)
{
    if (!f->primed) { f->y = x; f->primed = 1; return f->y; }
    f->y += f->a * (x - f->y);
    return f->y;
}

void bl_hp1_init(bl_hp1_t *f, double fc, double fs)
{
    double dt = 1.0 / fs, rc = 1.0 / (TWO_PI * fc);
    f->a = rc / (rc + dt);
    f->y = f->x1 = 0.0;
    f->primed = 0;
}

double bl_hp1_step(bl_hp1_t *f, double x)
{
    if (!f->primed) { f->x1 = x; f->y = 0.0; f->primed = 1; return 0.0; }
    f->y = f->a * (f->y + x - f->x1);
    f->x1 = x;
    return f->y;
}

/* ------------------------------------------------------------ spectrum */
void bl_spec_bank(const float *x, size_t n, double fs, double f0, double df,
                  int nbins, float *amp_out)
{
    int k;
    size_t i;
    if (nbins <= 0) return;
    if (n < 2 || !x || fs <= 0.0) {
        for (k = 0; k < nbins; k++) amp_out[k] = 0.0f;
        return;
    }
    double mean = 0.0;
    for (i = 0; i < n; i++) mean += x[i];
    mean /= (double)n;

    const double wth = TWO_PI / (double)n;      /* periodic Hann: w = .5-.5cos(wth*i) */
    const double wc = cos(wth);
    const double sumw = 0.5 * (double)n;        /* exact for periodic Hann, n >= 2 */

    for (k = 0; k < nbins; k++) {
        double f = f0 + df * (double)k;
        double om = TWO_PI * f / fs;
        double coeff = 2.0 * cos(om);
        double s1 = 0.0, s2 = 0.0;
        double c_cur = 1.0, c_prev = wc;       /* cos(wth*i), cos(wth*(i-1)); cos(-x)==cos(x) */
        for (i = 0; i < n; i++) {
            double w = 0.5 - 0.5 * c_cur;
            double s = ((double)x[i] - mean) * w + coeff * s1 - s2;
            s2 = s1; s1 = s;
            double c_next = 2.0 * wc * c_cur - c_prev;
            c_prev = c_cur; c_cur = c_next;
        }
        double p = s1 * s1 + s2 * s2 - coeff * s1 * s2;
        if (p < 0.0) p = 0.0;
        amp_out[k] = (float)(2.0 * sqrt(p) / sumw);
    }
}

int bl_spec_peak(const float *amp, int nbins, double f0, double df,
                 double *f_peak, double *a_peak)
{
    int k, kp = 0;
    if (nbins < 1 || !amp) return 0;
    for (k = 1; k < nbins; k++) if (amp[k] > amp[kp]) kp = k;
    if (!(amp[kp] > 0.0f)) return 0;

    double a = amp[kp], pos = (double)kp;
    if (kp > 0 && kp < nbins - 1) {
        double l = amp[kp - 1], c = amp[kp], r = amp[kp + 1];
        double dl, dc, dr;
        if (l > 0.0 && r > 0.0) { dl = log(l); dc = log(c); dr = log(r); }
        else                    { dl = l;      dc = c;      dr = r; }
        double den = dl - 2.0 * dc + dr;
        if (den < 0.0) {
            double d = 0.5 * (dl - dr) / den;
            if (d > 0.5) d = 0.5;
            if (d < -0.5) d = -0.5;
            pos += d;
            double v = dc - 0.25 * (dl - dr) * d;
            a = (l > 0.0 && r > 0.0) ? exp(v) : v;
        }
    }
    if (f_peak) *f_peak = f0 + df * pos;
    if (a_peak) *a_peak = a;
    return 1;
}

/* ------------------------------------------------------------ 3-phase */
/* a = e^{j120deg} */
#define A_RE (-0.5)
#define A_IM (0.86602540378443864676)

int bl_3ph_init(bl_3ph_t *e, double fs, double f_nom, double vnom_kv_ph_rms)
{
    int n = (int)floor(fs / f_nom + 0.5);
    if (n < 4 || n > BL_3PH_MAXN || fabs(fs / f_nom - (double)n) > 1e-6) return -1;
    memset(e, 0, sizeof *e);
    e->n = n;
    e->lag = n / 2;
    e->fs = fs;
    e->f_nom = f_nom;
    e->vpk_nom = vnom_kv_ph_rms * sqrt(2.0);
    e->alpha = 1.0 - exp(-1.0 / (0.025 * fs));   /* 25 ms smoothing of phase-rate vector */
    for (int m = 0; m < n; m++) {
        e->cr[m] = cos(TWO_PI * m / n);
        e->ci[m] = sin(TWO_PI * m / n);
    }
    e->f_hz = f_nom;
    return 0;
}

void bl_3ph_step(bl_3ph_t *e, double va, double vb, double vc)
{
    const int n = e->n;
    int h = e->head, m, ph;
    double pr[3], pi_[3];

    e->buf[0][h] = va; e->buf[1][h] = vb; e->buf[2][h] = vc;

    /* current-time phasor: P = (2/N) sum_m x[n-m] e^{+j w0 m T} */
    for (ph = 0; ph < 3; ph++) {
        const double *b = e->buf[ph];
        double sr = 0.0, si = 0.0;
        for (m = 0; m <= h; m++)      { double x = b[h - m];     sr += x * e->cr[m]; si += x * e->ci[m]; }
        for (; m < n; m++)            { double x = b[h - m + n]; sr += x * e->cr[m]; si += x * e->ci[m]; }
        pr[ph] = sr * 2.0 / n;
        pi_[ph] = si * 2.0 / n;
    }
    e->head = (h + 1 == n) ? 0 : h + 1;
    e->count++;

    /* sequence components */
    double b1r = A_RE * pr[1] - A_IM * pi_[1], b1i = A_RE * pi_[1] + A_IM * pr[1];   /* a*Pb  */
    double c1r = A_RE * pr[2] + A_IM * pi_[2], c1i = A_RE * pi_[2] - A_IM * pr[2];   /* a^2*Pc? see below */
    /* a^2 = e^{j240} = (-0.5, -0.866): a^2*Pc */
    double v1r = (pr[0] + b1r + c1r) / 3.0, v1i = (pi_[0] + b1i + c1i) / 3.0;
    /* V2 = (Pa + a^2 Pb + a Pc)/3 */
    double b2r = A_RE * pr[1] + A_IM * pi_[1], b2i = A_RE * pi_[1] - A_IM * pr[1];   /* a^2*Pb */
    double c2r = A_RE * pr[2] - A_IM * pi_[2], c2i = A_RE * pi_[2] + A_IM * pr[2];   /* a*Pc   */
    double v2r = (pr[0] + b2r + c2r) / 3.0, v2i = (pi_[0] + b2i + c2i) / 3.0;

    const double inv = 1.0 / e->vpk_nom;
    double mag1 = hypot(v1r, v1i);
    e->v_pu = mag1 * inv;
    e->v_neg_pu = hypot(v2r, v2i) * inv;
    for (ph = 0; ph < 3; ph++) e->mag_pu[ph] = hypot(pr[ph], pi_[ph]) * inv;
    e->theta = atan2(v1i, v1r);

    /* frequency from phase rate over a half-cycle lag, vector-smoothed */
    const int L = e->lag, hl = L;
    int slot = (int)((e->count - 1) % hl);
    if (e->count > (long)n + L) {   /* window full AND lagged phasor clean */
        int old = slot;                    /* slot holds V1[t-L] */
        double q0r = v1r * e->hr[old] + v1i * e->hi[old];   /* V1 * conj(V1_old) */
        double q0i = v1i * e->hr[old] - v1r * e->hi[old];
        /* remove the nominal rotation over L samples: multiply by e^{-j 2 pi L/N} */
        double qr = q0r * e->cr[L] + q0i * e->ci[L];
        double qi = q0i * e->cr[L] - q0r * e->ci[L];
        if (!e->qprimed) { e->qr = qr; e->qi = qi; e->qprimed = 1; }
        else { e->qr += e->alpha * (qr - e->qr); e->qi += e->alpha * (qi - e->qi); }
        if (mag1 * inv > 0.05 && hypot(e->qr, e->qi) > 0.0) {
            double dth = atan2(e->qi, e->qr);          /* rad over L samples */
            e->f_hz = e->f_nom + dth * e->fs / (TWO_PI * (double)L);
        }
        e->valid = 1;
    }
    e->hr[slot] = v1r; e->hi[slot] = v1i;
}

/* ------------------------------------------------------------ RMS */
int bl_rms_init(bl_rms_t *r, int n)
{
    if (n < 1 || n > BL_3PH_MAXN) return -1;
    memset(r, 0, sizeof *r);
    r->n = n;
    return 0;
}

double bl_rms_step(bl_rms_t *r, double x)
{
    double sq = x * x;
    r->sum += sq - r->sq[r->head];
    r->sq[r->head] = sq;
    if (++r->head == r->n) {
        r->head = 0;
        /* re-sum once per cycle to stop round-off drift */
        double s = 0.0;
        for (int i = 0; i < r->n; i++) s += r->sq[i];
        r->sum = s;
    }
    if (r->filled < r->n) r->filled++;
    double v = r->sum / (double)r->filled;
    r->rms = v > 0.0 ? sqrt(v) : 0.0;
    return r->rms;
}
