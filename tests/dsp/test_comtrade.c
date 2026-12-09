#include "test_util.h"
#include "comtrade.h"
#include <stdlib.h>
#include <string.h>

#define PI 3.14159265358979323846
#define NS 480
#define FS 4800.0

/* Known test signals (check_comtrade.py re-derives these independently). */
static double sig(int ch, int n)  /* n = 0-based sample */
{
    double t = n / FS;
    if (ch == 0) return 130.0 * sin(2 * PI * 60.0 * t);        /* kV, range 150 */
    if (ch == 1) return 1.5 * cos(2 * PI * 60.0 * t);          /* kA, range 2 */
    return 100.0 + 50.0 * sin(2 * PI * 0.8 * t);               /* MW, offset 100, range 60 */
}

static char *rd(char *buf, size_t n, FILE *f) { char *r = fgets(buf, (int)n, f); if (r) { size_t l = strlen(buf); while (l && (buf[l-1]=='\n'||buf[l-1]=='\r')) buf[--l] = 0; } return r; }

int main(int argc, char **argv)
{
    const char *base = argc > 1 ? argv[1] : "out/ct_test";
    bl_ct_analog_t an[3] = {
        {"VA", "A", "kV", 150.0, 0.0},
        {"IA", "A", "kA", 2.0, 0.0},
        {"P",  "",  "MW", 60.0, 100.0},
    };
    bl_ct_digital_t dg[2] = {{"TRIG"}, {"RT_ACTIVE"}};
    bl_ct_config_t cfg = {
        .station = "BALLAST", .device_id = "REC1", .nominal_freq = 60.0, .sample_rate = FS,
        .start_time = {1733800000, 250000}, .trigger_time = {1733800000, 350000},
        .analog = an, .n_analog = 3, .digital = dg, .n_digital = 2,
    };
    bl_ct_t w;
    CHECK("open", bl_ct_open(&w, base, &cfg) == 0);
    for (int n = 0; n < NS; n++) {
        float x[3] = {(float)sig(0, n), (float)sig(1, n), (float)sig(2, n)};
        uint8_t d[2] = {(uint8_t)(n >= 240), (uint8_t)((n % 100) < 50)};
        if (bl_ct_write_sample(&w, (uint32_t)n + 1, (uint64_t)llround(n * 1e6 / FS), x, d) != 0) { CHECK("write", 0); break; }
    }
    /* out-of-range clamps */
    CHECK("close", bl_ct_close(&w) == 0);
    CHECK("no clamping", w.n_clamped == 0);

    /* ---- re-parse cfg ---- */
    char p[300], l[1024];
    snprintf(p, sizeof p, "%s.cfg", base);
    FILE *f = fopen(p, "r");
    CHECK("cfg opens", f != NULL);
    if (!f) return 1;
    rd(l, sizeof l, f);
    CHECK("line1 station,id,2013", strcmp(l, "BALLAST,REC1,2013") == 0);
    rd(l, sizeof l, f);
    int tt, na, nd;
    CHECK("line2 TT,nA,nD", sscanf(l, "%d,%dA,%dD", &tt, &na, &nd) == 3 && tt == 5 && na == 3 && nd == 2);
    double A[3], B[3];
    for (int i = 0; i < 3; i++) {
        rd(l, sizeof l, f);
        int idx, mn, mx; char nm[16], ph[8], cc[8], un[8], ps[4];
        double a, b, sk, pr, sc;
        /* fields: idx,name,ph,ccbm,unit,a,b,skew,min,max,primary,secondary,PS (ph/ccbm may be empty) */
        char *tok[16]; int nt = 0; char *s = l;
        tok[nt++] = s;
        while (*s && nt < 16) { if (*s == ',') { *s = 0; tok[nt++] = s + 1; } s++; }
        idx = atoi(tok[0]); snprintf(nm, sizeof nm, "%s", tok[1]); snprintf(ph, sizeof ph, "%s", tok[2]);
        snprintf(cc, sizeof cc, "%s", tok[3]); snprintf(un, sizeof un, "%s", tok[4]);
        a = atof(tok[5]); b = atof(tok[6]); sk = atof(tok[7]); mn = atoi(tok[8]); mx = atoi(tok[9]);
        pr = atof(tok[10]); sc = atof(tok[11]); snprintf(ps, sizeof ps, "%s", tok[12]);
        (void)sk; (void)pr; (void)sc;
        CHECK("analog line has 13 fields", nt == 13);
        CHECK("analog idx/name/unit", idx == i + 1 && strcmp(nm, an[i].name) == 0 && strcmp(un, an[i].unit) == 0);
        CHECK("analog min/max/PS", mn == -32767 && mx == 32767 && strcmp(ps, "P") == 0);
        A[i] = a; B[i] = b;
        (void)ph;
    }
    CHECK_NEAR("scale a for VA", A[0], 150.0 / 32767.0, 1e-9);
    CHECK_NEAR("offset b for P", B[2], 100.0, 1e-9);
    rd(l, sizeof l, f); CHECK("digital 1", strcmp(l, "1,TRIG,,,0") == 0);
    rd(l, sizeof l, f); CHECK("digital 2", strcmp(l, "2,RT_ACTIVE,,,0") == 0);
    rd(l, sizeof l, f); CHECK("line freq", atof(l) == 60.0);
    rd(l, sizeof l, f); CHECK("nrates 1", strcmp(l, "1") == 0);
    rd(l, sizeof l, f);
    double samp; unsigned endsamp;
    CHECK("samp,endsamp", sscanf(l, "%lf,%u", &samp, &endsamp) == 2 && samp == FS && endsamp == NS);
    rd(l, sizeof l, f);
    /* 1733800000 = 2024-12-10 03:06:40 UTC */
    CHECK("start timestamp", strcmp(l, "10/12/2024,03:06:40.250000") == 0);
    rd(l, sizeof l, f); CHECK("trigger timestamp", strcmp(l, "10/12/2024,03:06:40.350000") == 0);
    rd(l, sizeof l, f); CHECK("ASCII", strcmp(l, "ASCII") == 0);
    rd(l, sizeof l, f); CHECK("timemult 1.0", atof(l) == 1.0);
    rd(l, sizeof l, f); CHECK("time_code,local_code", strcmp(l, "0,0") == 0);
    rd(l, sizeof l, f); CHECK("tmq_code,leapsec", strcmp(l, "0,0") == 0);
    CHECK("no trailing lines", rd(l, sizeof l, f) == NULL);
    fclose(f);

    /* ---- re-parse dat ---- */
    snprintf(p, sizeof p, "%s.dat", base);
    f = fopen(p, "r");
    CHECK("dat opens", f != NULL);
    if (!f) return 1;
    int rows = 0, bad = 0, badts = 0, baddig = 0;
    double maxlsb = 0;
    while (rd(l, sizeof l, f)) {
        long v[7]; int nv = 0; char *s = l, *e;
        while (*s && nv < 7) { v[nv++] = strtol(s, &e, 10); s = (*e == ',') ? e + 1 : e; if (e == s && *e == 0) break; }
        if (nv != 7) { bad++; continue; }
        int n = (int)v[0] - 1;
        if (v[0] != rows + 1) bad++;
        if (v[1] != (long)llround(n * 1e6 / FS)) badts++;
        for (int i = 0; i < 3; i++) {
            double got = A[i] * (double)v[2 + i] + B[i];
            double err = fabs(got - sig(i, n)) / A[i];
            if (err > maxlsb) maxlsb = err;
        }
        if (v[5] != (n >= 240) || v[6] != ((n % 100) < 50)) baddig++;
        rows++;
    }
    fclose(f);
    CHECK("dat row count == 480", rows == NS);
    CHECK("dat rows well formed and sequential", bad == 0);
    CHECK("dat timestamps", badts == 0);
    CHECK("dat digital values", baddig == 0);
    CHECK_NEAR("scaling roundtrip max error (LSB)", maxlsb, 0.0, 1.0);

    /* ---- clamp and bad-argument behaviour ---- */
    bl_ct_t w2;
    snprintf(p, sizeof p, "%s_clamp", base);
    CHECK("open clamp file", bl_ct_open(&w2, p, &cfg) == 0);
    float big[3] = {1e6f, -1e6f, NAN}; uint8_t d0[2] = {0, 0};
    bl_ct_write_sample(&w2, 1, 0, big, d0);
    CHECK("close clamp file", bl_ct_close(&w2) == 0);
    CHECK("clamped counted (3)", w2.n_clamped == 3);
    bl_ct_analog_t badan[1] = {{"X", "", "u", 0.0, 0.0}};
    bl_ct_config_t bc = cfg; bc.analog = badan; bc.n_analog = 1;
    CHECK("range <= 0 rejected", bl_ct_open(&w2, p, &bc) == -1);

    printf("%s\n", g_fail ? "test_comtrade: FAILED" : "test_comtrade: all passed");
    return g_fail != 0;
}
