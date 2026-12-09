#define _POSIX_C_SOURCE 200809L
#include "comtrade.h"
#include <math.h>
#include <string.h>
#include <time.h>

static void copy_clean(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    if (!src) src = "";
    for (; src[i] && i + 1 < cap; i++) {
        char c = src[i];
        dst[i] = (c == ',' || c == '\n' || c == '\r') ? '_' : c;
    }
    dst[i] = '\0';
}

static void fmt_time(char *out, size_t cap, bl_ct_time_t t)
{
    time_t s = (time_t)t.sec;
    int64_t us = t.usec;
    struct tm tm;
    if (us < 0 || us > 999999) { s += (time_t)(us / 1000000); us %= 1000000; if (us < 0) { us += 1000000; s--; } }
    if (!gmtime_r(&s, &tm)) memset(&tm, 0, sizeof tm), tm.tm_mday = 1, tm.tm_year = 70;
    snprintf(out, cap, "%02d/%02d/%04d,%02d:%02d:%02d.%06ld", tm.tm_mday, tm.tm_mon + 1,
             tm.tm_year + 1900, tm.tm_hour, tm.tm_min, tm.tm_sec, (long)us);
}

static int write_cfg(bl_ct_t *w, uint32_t endsamp)
{
    char p[300], ts[48], tt[48];
    snprintf(p, sizeof p, "%s.cfg", w->path);
    FILE *f = fopen(p, "wb");     /* "wb": LF line ends on every platform */
    if (!f) return -1;
    const bl_ct_config_t *c = &w->cfg;
    fprintf(f, "%s,%s,2013\n", w->station, w->device);
    fprintf(f, "%d,%dA,%dD\n", c->n_analog + c->n_digital, c->n_analog, c->n_digital);
    for (int i = 0; i < c->n_analog; i++) {
        const bl_ct_analog_t *a = &w->an[i];
        fprintf(f, "%d,%s,%s,,%s,%.9g,%.9g,0,%d,%d,1,1,P\n", i + 1, a->name, a->phase, a->unit,
                w->a[i], a->offset, -BL_CT_FULLSCALE, BL_CT_FULLSCALE);
    }
    for (int i = 0; i < c->n_digital; i++)
        fprintf(f, "%d,%s,,,0\n", i + 1, w->dg[i].name);
    fprintf(f, "%.6g\n", c->nominal_freq);
    fprintf(f, "1\n");
    fprintf(f, "%.9g,%u\n", c->sample_rate, (unsigned)endsamp);
    fmt_time(ts, sizeof ts, c->start_time);
    fmt_time(tt, sizeof tt, c->trigger_time);
    fprintf(f, "%s\n%s\n", ts, tt);
    fprintf(f, "ASCII\n");
    fprintf(f, "1.0\n");
    fprintf(f, "0,0\n");   /* time_code (UTC), local_code */
    fprintf(f, "0,0\n");   /* tmq_code (locked), leapsec (none) */
    int bad = ferror(f);
    if (fclose(f) != 0) bad = 1;
    return bad ? -1 : 0;
}

int bl_ct_open(bl_ct_t *w, const char *path_noext, const bl_ct_config_t *cfg)
{
    if (!w || !path_noext || !cfg) return -1;
    memset(w, 0, sizeof *w);
    if (cfg->n_analog < 0 || cfg->n_analog > BL_CT_MAX_ANALOG ||
        cfg->n_digital < 0 || cfg->n_digital > BL_CT_MAX_DIGITAL ||
        (cfg->n_analog && !cfg->analog) || (cfg->n_digital && !cfg->digital) ||
        !(cfg->sample_rate > 0.0) || strlen(path_noext) + 5 >= sizeof w->path)
        return -1;
    strcpy(w->path, path_noext);
    w->cfg = *cfg;
    copy_clean(w->station, sizeof w->station, cfg->station);
    copy_clean(w->device, sizeof w->device, cfg->device_id);
    for (int i = 0; i < cfg->n_analog; i++) {
        const bl_ct_analog_t *s = &cfg->analog[i];
        if (!(s->range > 0.0)) return -1;
        copy_clean(w->an_name[i], sizeof w->an_name[i], s->name);
        copy_clean(w->an_ph[i], sizeof w->an_ph[i], s->phase);
        copy_clean(w->an_unit[i], sizeof w->an_unit[i], s->unit);
        w->an[i].name = w->an_name[i]; w->an[i].phase = w->an_ph[i]; w->an[i].unit = w->an_unit[i];
        w->an[i].range = s->range; w->an[i].offset = s->offset;
        w->a[i] = s->range / (double)BL_CT_FULLSCALE;
    }
    for (int i = 0; i < cfg->n_digital; i++) {
        copy_clean(w->dg_name[i], sizeof w->dg_name[i], cfg->digital[i].name);
        w->dg[i].name = w->dg_name[i];
    }
    w->cfg.analog = w->an; w->cfg.digital = w->dg;
    w->cfg.station = w->station; w->cfg.device_id = w->device;

    if (write_cfg(w, 0) != 0) return -1;
    char p[300];
    snprintf(p, sizeof p, "%s.dat", w->path);
    w->dat = fopen(p, "wb");
    if (!w->dat) return -1;
    setvbuf(w->dat, w->buf, _IOFBF, sizeof w->buf);
    return 0;
}

/* writes decimal v at p, returns new p */
static char *put_i64(char *p, int64_t v)
{
    char t[24]; int n = 0;
    uint64_t u;
    if (v < 0) { *p++ = '-'; u = (uint64_t)0 - (uint64_t)v; } else u = (uint64_t)v;
    do { t[n++] = (char)('0' + u % 10); u /= 10; } while (u);
    while (n) *p++ = t[--n];
    return p;
}

int bl_ct_write_sample(bl_ct_t *w, uint32_t sample_number, uint64_t timestamp_us,
                       const float *analog, const uint8_t *digital)
{
    if (!w || !w->dat || w->err) return -1;
    char line[BL_CT_MAX_ANALOG * 8 + BL_CT_MAX_DIGITAL * 2 + 48];
    char *p = line;
    p = put_i64(p, sample_number); *p++ = ',';
    p = put_i64(p, (int64_t)timestamp_us);
    for (int i = 0; i < w->cfg.n_analog; i++) {
        double x = analog ? (double)analog[i] : 0.0;
        long n;
        if (x != x) { n = 0; w->n_clamped++; }
        else {
            double q = (x - w->an[i].offset) / w->a[i];
            if (q > BL_CT_FULLSCALE) { n = BL_CT_FULLSCALE; w->n_clamped++; }
            else if (q < -BL_CT_FULLSCALE) { n = -BL_CT_FULLSCALE; w->n_clamped++; }
            else n = lround(q);
        }
        *p++ = ',';
        p = put_i64(p, n);
    }
    for (int i = 0; i < w->cfg.n_digital; i++) {
        *p++ = ',';
        *p++ = (digital && digital[i]) ? '1' : '0';
    }
    *p++ = '\n';
    if (fwrite(line, 1, (size_t)(p - line), w->dat) != (size_t)(p - line)) { w->err = 1; return -1; }
    w->n_samples++;
    w->last_sample = sample_number;
    return 0;
}

int bl_ct_close(bl_ct_t *w)
{
    int rc = 0;
    if (!w) return -1;
    if (w->dat) {
        if (fflush(w->dat) != 0 || ferror(w->dat)) rc = -1;
        if (fclose(w->dat) != 0) rc = -1;
        w->dat = NULL;
        if (w->err) rc = -1;
        if (write_cfg(w, w->last_sample) != 0) rc = -1;
    } else rc = -1;
    return rc;
}
