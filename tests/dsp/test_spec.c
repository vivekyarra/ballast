#include "test_util.h"
#include "dsp.h"
#include <stdlib.h>

#define PI 3.14159265358979323846

static unsigned long long rs = 88172645463325252ULL;
static double urand(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (double)(rs >> 11) / 9007199254740992.0; }
static double grand(void) { double s = 0; for (int i = 0; i < 12; i++) s += urand(); return s - 6.0; }

int main(void)
{
    /* Goertzel + peak */
    enum { N = 2000, NB = 200 };
    static float x[N], amp[NB];
    for (int i = 0; i < N; i++) {
        double t = i / 100.0;
        x[i] = (float)(5.0 + 18.0 * sin(2 * PI * 0.8 * t + 0.3) + 4.0 * sin(2 * PI * 3.3 * t + 1.1) + 1.5 * grand());
    }
    bl_spec_bank(x, N, 100.0, 0.1, 0.1, NB, amp);
    double fp = 0, ap = 0;
    int ok = bl_spec_peak(amp, NB, 0.1, 0.1, &fp, &ap);
    CHECK("spec_peak returns 1", ok == 1);
    CHECK_NEAR("goertzel peak freq (Hz)", fp, 0.8, 0.05);
    CHECK_NEAR("goertzel peak amp", ap, 18.0, 1.0);
    CHECK_NEAR("goertzel 3.3 Hz bin amp", amp[32], 4.0, 0.7);

    /* exact bin amplitude, no noise, DC removed */
    for (int i = 0; i < N; i++) x[i] = (float)(100.0 + 7.0 * cos(2 * PI * 5.0 * i / 100.0 + 0.7));
    bl_spec_bank(x, N, 100.0, 0.1, 0.1, NB, amp);
    CHECK_NEAR("pure tone 7.0 at 5.0 Hz bin", amp[49], 7.0, 0.01);
    ok = bl_spec_peak(amp, NB, 0.1, 0.1, &fp, &ap);
    CHECK_NEAR("pure tone peak freq", fp, 5.0, 0.01);

    /* off-bin tone: parabolic interpolation */
    for (int i = 0; i < N; i++) x[i] = (float)(10.0 * sin(2 * PI * 2.43 * i / 100.0));
    bl_spec_bank(x, N, 100.0, 0.1, 0.1, NB, amp);
    bl_spec_peak(amp, NB, 0.1, 0.1, &fp, &ap);
    CHECK_NEAR("off-bin tone 2.43 Hz interpolated", fp, 2.43, 0.02);
    /* Hann scalloping: up to -1.4 dB for a tone between bins, so allow 1.0 */
    CHECK_NEAR("off-bin tone amplitude (scalloping)", ap, 10.0, 1.0);

    /* edge cases */
    float z[4] = {0, 0, 0, 0};
    CHECK("peak on all-zero returns 0", bl_spec_peak(z, 4, 0.1, 0.1, &fp, &ap) == 0);

    /* filters */
    bl_lp1_t lp; bl_hp1_t hp;
    bl_lp1_init(&lp, 1.0, 1000.0); bl_hp1_init(&hp, 1.0, 1000.0);
    double y = 0;
    for (int i = 0; i < 10000; i++) y = bl_lp1_step(&lp, 3.0);
    CHECK_NEAR("LP passes DC", y, 3.0, 1e-9);
    for (int i = 0; i < 10000; i++) y = bl_hp1_step(&hp, 3.0);
    CHECK_NEAR("HP blocks DC", y, 0.0, 1e-3);
    /* gain at 10 Hz of 1 Hz LP ~ 0.0995, HP ~ 0.995 */
    bl_lp1_init(&lp, 1.0, 1000.0); bl_hp1_init(&hp, 1.0, 1000.0);
    double mlp = 0, mhp = 0;
    for (int i = 0; i < 5000; i++) {
        double s = sin(2 * PI * 10.0 * i / 1000.0);
        double a = bl_lp1_step(&lp, s), b = bl_hp1_step(&hp, s);
        if (i > 2000) { if (fabs(a) > mlp) mlp = fabs(a); if (fabs(b) > mhp) mhp = fabs(b); }
    }
    CHECK_NEAR("LP gain at 10*fc", mlp, 0.0995, 0.01);
    CHECK_NEAR("HP gain at 10*fc", mhp, 0.995, 0.01);

    /* RMS */
    bl_rms_t r; bl_rms_init(&r, 80);
    double rv = 0;
    for (int i = 0; i < 4800; i++) rv = bl_rms_step(&r, 2.0 * sin(2 * PI * 60.0 * i / 4800.0));
    CHECK_NEAR("RMS of amp-2 sine", rv, 2.0 / sqrt(2.0), 1e-6);
    for (int i = 0; i < 80; i++) rv = bl_rms_step(&r, 0.0);
    CHECK_NEAR("RMS after one silent cycle", rv, 0.0, 1e-6);

    printf("%s\n", g_fail ? "test_spec: FAILED" : "test_spec: all passed");
    return g_fail != 0;
}
