#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "net.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- writer ----------------
 * w->first == 1 means "nothing emitted yet at this nesting level", so no comma is needed. */

static int jw_grow(bl_jw_t *w, size_t extra) {
  if (!w->buf) { w->cap = 0; w->len = 0; }
  if (w->buf && w->len + extra + 1 <= w->cap) return 1;
  size_t nc = w->cap ? w->cap : 256;
  while (nc < w->len + extra + 1) nc *= 2;
  char *nb = (char *)realloc(w->buf, nc);
  if (!nb) return 0;
  w->buf = nb; w->cap = nc;
  return 1;
}
static void jw_put(bl_jw_t *w, const char *s, size_t n) {
  if (!jw_grow(w, n)) return;
  memcpy(w->buf + w->len, s, n);
  w->len += n;
  w->buf[w->len] = 0;
}
static void jw_puts(bl_jw_t *w, const char *s) { jw_put(w, s, strlen(s)); }
static void jw_comma(bl_jw_t *w) {
  if (!w->first) jw_put(w, ",", 1);
  w->first = 0;
}
static void jw_string(bl_jw_t *w, const char *s) {
  static const char hex[] = "0123456789abcdef";
  jw_put(w, "\"", 1);
  if (s) {
    const char *run = s;
    for (const char *p = s;; p++) {
      unsigned char ch = (unsigned char)*p;
      if (ch && ch >= 0x20 && ch != '"' && ch != '\\') continue;
      if (p > run) jw_put(w, run, (size_t)(p - run));
      if (!ch) break;
      switch (ch) {
        case '"': jw_put(w, "\\\"", 2); break;
        case '\\': jw_put(w, "\\\\", 2); break;
        case '\n': jw_put(w, "\\n", 2); break;
        case '\r': jw_put(w, "\\r", 2); break;
        case '\t': jw_put(w, "\\t", 2); break;
        case '\b': jw_put(w, "\\b", 2); break;
        case '\f': jw_put(w, "\\f", 2); break;
        default: {
          char e[6] = {'\\', 'u', '0', '0', hex[ch >> 4], hex[ch & 15]};
          jw_put(w, e, 6);
        }
      }
      run = p + 1;
    }
  }
  jw_put(w, "\"", 1);
}
static void jw_number(bl_jw_t *w, double v) {
  char t[40];
  if (!isfinite(v)) { jw_puts(w, "null"); return; }
  /* integers (counters, epoch ms) exactly; other large values (timestamps) with full
     precision; small physical values compactly. %.6g alone rounded 2,402,327 samples to
     2,402,320 and an epoch-ms timestamp by up to an hour. */
  if (fabs(v) < 9007199254740992.0 && v == floor(v)) snprintf(t, sizeof t, "%.0f", v);
  else if (fabs(v) >= 1e5) snprintf(t, sizeof t, "%.15g", v);
  else snprintf(t, sizeof t, "%.6g", v);
  jw_puts(w, t);
}
static void jw_key(bl_jw_t *w, const char *key) {
  jw_comma(w);
  jw_string(w, key);
  jw_put(w, ":", 1);
}

void bl_jw_init(bl_jw_t *w) {
  w->buf = NULL; w->len = 0; w->cap = 0; w->first = 1;
  if (jw_grow(w, 0)) w->buf[0] = 0;
}
void bl_jw_free(bl_jw_t *w) { free(w->buf); w->buf = NULL; w->len = w->cap = 0; w->first = 1; }

void bl_jw_obj_begin(bl_jw_t *w) { jw_comma(w); jw_put(w, "{", 1); w->first = 1; }
void bl_jw_obj_end(bl_jw_t *w) { jw_put(w, "}", 1); w->first = 0; }
void bl_jw_obj_in_arr_begin(bl_jw_t *w) { bl_jw_obj_begin(w); }
void bl_jw_obj_key_begin(bl_jw_t *w, const char *key) { jw_key(w, key); jw_put(w, "{", 1); w->first = 1; }
void bl_jw_arr_begin(bl_jw_t *w, const char *key) {
  if (key) jw_key(w, key); else jw_comma(w);
  jw_put(w, "[", 1); w->first = 1;
}
void bl_jw_arr_end(bl_jw_t *w) { jw_put(w, "]", 1); w->first = 0; }
void bl_jw_key_str(bl_jw_t *w, const char *key, const char *v) { jw_key(w, key); jw_string(w, v); }
void bl_jw_key_num(bl_jw_t *w, const char *key, double v) { jw_key(w, key); jw_number(w, v); }
void bl_jw_key_bool(bl_jw_t *w, const char *key, int v) { jw_key(w, key); jw_puts(w, v ? "true" : "false"); }
void bl_jw_key_int(bl_jw_t *w, const char *key, long long v) {
  char t[32]; snprintf(t, sizeof t, "%lld", v);
  jw_key(w, key); jw_puts(w, t);
}
void bl_jw_key_raw(bl_jw_t *w, const char *key, const char *json) { jw_key(w, key); jw_puts(w, json && *json ? json : "null"); }
void bl_jw_num(bl_jw_t *w, double v) { jw_comma(w); jw_number(w, v); }
void bl_jw_int(bl_jw_t *w, long long v) { char t[32]; snprintf(t, sizeof t, "%lld", v); jw_comma(w); jw_puts(w, t); }
void bl_jw_str(bl_jw_t *w, const char *v) { jw_comma(w); jw_string(w, v); }

/* ---------------- reader ---------------- */

static const char *skipws(const char *p) {
  while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
  return p;
}
/* p at opening quote; returns pointer just past the closing quote, or NULL */
static const char *skip_string(const char *p) {
  p++;
  while (*p && *p != '"') { if (*p == '\\' && p[1]) p++; p++; }
  return *p == '"' ? p + 1 : NULL;
}
static const char *skip_value(const char *p) {
  p = skipws(p);
  if (*p == '"') return skip_string(p);
  if (*p == '{' || *p == '[') {
    int depth = 0;
    while (*p) {
      if (*p == '"') { p = skip_string(p); if (!p) return NULL; continue; }
      if (*p == '{' || *p == '[') depth++;
      else if (*p == '}' || *p == ']') { if (--depth == 0) return p + 1; }
      p++;
    }
    return NULL;
  }
  while (*p && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\n' && *p != '\r' && *p != '\t') p++;
  return p;
}
/* find value of top-level key (exact, length kl) in object at json */
static const char *find_top(const char *json, const char *key, size_t kl) {
  const char *p = skipws(json);
  if (*p != '{') return NULL;
  p = skipws(p + 1);
  while (*p && *p != '}') {
    if (*p != '"') return NULL;
    const char *ks = p + 1;
    const char *ke = skip_string(p);
    if (!ke) return NULL;
    size_t l = (size_t)(ke - 1 - ks);
    p = skipws(ke);
    if (*p != ':') return NULL;
    p = skipws(p + 1);
    if (l == kl && memcmp(ks, key, kl) == 0) return p;
    p = skip_value(p);
    if (!p) return NULL;
    p = skipws(p);
    if (*p == ',') p = skipws(p + 1);
  }
  return NULL;
}
static const char *json_find(const char *json, const char *key) {
  if (!json || !key) return NULL;
  const char *v = find_top(json, key, strlen(key));
  if (v) return v;
  for (const char *d = strchr(key, '.'); d; d = strchr(d + 1, '.')) {
    const char *o = find_top(json, key, (size_t)(d - key));
    if (o && *o == '{') {
      v = json_find(o, d + 1);
      if (v) return v;
    }
  }
  return NULL;
}

static void emit(char *out, size_t *o, size_t n, unsigned char c) { if (*o + 1 < n) out[*o] = (char)c; (*o)++; }
static void emit_utf8(char *out, size_t *o, size_t n, unsigned cp) {
  if (cp < 0x80) emit(out, o, n, (unsigned char)cp);
  else if (cp < 0x800) { emit(out, o, n, (unsigned char)(0xC0 | (cp >> 6))); emit(out, o, n, (unsigned char)(0x80 | (cp & 63))); }
  else if (cp < 0x10000) {
    emit(out, o, n, (unsigned char)(0xE0 | (cp >> 12))); emit(out, o, n, (unsigned char)(0x80 | ((cp >> 6) & 63)));
    emit(out, o, n, (unsigned char)(0x80 | (cp & 63)));
  } else {
    emit(out, o, n, (unsigned char)(0xF0 | (cp >> 18))); emit(out, o, n, (unsigned char)(0x80 | ((cp >> 12) & 63)));
    emit(out, o, n, (unsigned char)(0x80 | ((cp >> 6) & 63))); emit(out, o, n, (unsigned char)(0x80 | (cp & 63)));
  }
}
static int hex4(const char *p, unsigned *v) {
  unsigned r = 0;
  for (int i = 0; i < 4; i++) {
    char c = p[i]; unsigned d;
    if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
    else if (c >= 'a' && c <= 'f') d = (unsigned)(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') d = (unsigned)(c - 'A' + 10);
    else return 0;
    r = r * 16 + d;
  }
  *v = r; return 1;
}

int bl_json_get_str(const char *json, const char *key, char *out, size_t n) {
  const char *v = json_find(json, key);
  if (!v || *v != '"' || !out || n == 0) return 0;
  size_t o = 0;
  v++;
  while (*v && *v != '"') {
    if (*v != '\\') { emit(out, &o, n, (unsigned char)*v++); continue; }
    v++;
    switch (*v) {
      case 'n': emit(out, &o, n, '\n'); v++; break;
      case 't': emit(out, &o, n, '\t'); v++; break;
      case 'r': emit(out, &o, n, '\r'); v++; break;
      case 'b': emit(out, &o, n, '\b'); v++; break;
      case 'f': emit(out, &o, n, '\f'); v++; break;
      case 'u': {
        unsigned cp;
        if (!hex4(v + 1, &cp)) return 0;
        v += 5;
        if (cp >= 0xD800 && cp < 0xDC00 && v[0] == '\\' && v[1] == 'u') {
          unsigned lo;
          if (hex4(v + 2, &lo) && lo >= 0xDC00 && lo < 0xE000) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); v += 6; }
        }
        emit_utf8(out, &o, n, cp);
        break;
      }
      case 0: return 0;
      default: emit(out, &o, n, (unsigned char)*v++); break; /* \" \\ \/ */
    }
  }
  if (*v != '"') return 0;
  out[o < n ? o : n - 1] = 0;
  return 1;
}

int bl_json_get_num(const char *json, const char *key, double *out) {
  const char *v = json_find(json, key);
  if (!v || !(*v == '-' || (*v >= '0' && *v <= '9'))) return 0;
  char *end;
  double d = strtod(v, &end);
  if (end == v) return 0;
  if (out) *out = d;
  return 1;
}

int bl_json_get_bool(const char *json, const char *key, int *out) {
  const char *v = json_find(json, key);
  if (!v) return 0;
  if (strncmp(v, "true", 4) == 0) { if (out) *out = 1; return 1; }
  if (strncmp(v, "false", 5) == 0) { if (out) *out = 0; return 1; }
  return 0;
}
