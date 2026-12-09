/*
 * comtrade.h - IEEE C37.111-2013 COMTRADE writer (ASCII .dat), portable C11.
 *
 * Analog values are stored as integers n with  value = a*n + b  (a, b in the .cfg).
 * For each channel the caller declares an expected range R around an offset b:
 * values in [b-R, b+R] map to n in [-32767, 32767] with a = R/32767. Out-of-range
 * values are clamped (counted in .n_clamped). Writing uses a private 64 KiB stdio
 * buffer; no allocation. The .cfg is written at open (provisional, endsamp = 0) and
 * rewritten with final counts at close. Number formatting uses snprintf for the
 * .cfg only; do not call setlocale() to a comma-decimal locale.
 */
#ifndef BALLAST_COMTRADE_H
#define BALLAST_COMTRADE_H

#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BL_CT_MAX_ANALOG  32
#define BL_CT_MAX_DIGITAL 32
#define BL_CT_FULLSCALE   32767

typedef struct {
    const char *name;    /* e.g. "VA" */
    const char *phase;   /* e.g. "A" (may be NULL or "") */
    const char *unit;    /* e.g. "kV" */
    double range;        /* expected max |x - offset| (> 0) */
    double offset;       /* b in value = a*n + b (usually 0) */
} bl_ct_analog_t;

typedef struct { const char *name; } bl_ct_digital_t;

typedef struct { int64_t sec; int32_t usec; } bl_ct_time_t;   /* UTC epoch */

typedef struct {
    const char *station;       /* "BALLAST" */
    const char *device_id;
    double nominal_freq;       /* line frequency, Hz */
    double sample_rate;        /* Hz */
    bl_ct_time_t start_time;   /* time of first sample */
    bl_ct_time_t trigger_time;
    const bl_ct_analog_t  *analog;  int n_analog;
    const bl_ct_digital_t *digital; int n_digital;
} bl_ct_config_t;

typedef struct {
    FILE *dat;
    char  path[256];
    char  buf[1 << 16];
    bl_ct_config_t cfg;                           /* strings deep-copied below */
    bl_ct_analog_t an[BL_CT_MAX_ANALOG];
    char  an_name[BL_CT_MAX_ANALOG][32], an_ph[BL_CT_MAX_ANALOG][8], an_unit[BL_CT_MAX_ANALOG][16];
    bl_ct_digital_t dg[BL_CT_MAX_DIGITAL];
    char  dg_name[BL_CT_MAX_DIGITAL][32];
    char  station[64], device[64];
    double a[BL_CT_MAX_ANALOG];                   /* scale factors */
    uint64_t n_samples, n_clamped;
    uint32_t last_sample;
    int   err;
} bl_ct_t;

/* path_noext: ".cfg" and ".dat" are appended. Returns 0 on success, -1 on error
 * (bad arguments, too many channels, range <= 0, or I/O failure). */
int bl_ct_open(bl_ct_t *w, const char *path_noext, const bl_ct_config_t *cfg);

/* sample_number is 1-based per the standard; timestamp_us is microseconds since the
 * first sample. analog[n_analog], digital[n_digital] (non-zero = 1). 0 / -1. */
int bl_ct_write_sample(bl_ct_t *w, uint32_t sample_number, uint64_t timestamp_us,
                       const float *analog, const uint8_t *digital);

/* Flushes, closes .dat, rewrites .cfg with final endsamp. 0 / -1. Safe if open failed. */
int bl_ct_close(bl_ct_t *w);

#ifdef __cplusplus
}
#endif
#endif
