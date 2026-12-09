#include "net_int.h"

static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

size_t bl_base64_encode(const void *data, size_t len, char *out) {
  const uint8_t *p = (const uint8_t *)data;
  size_t o = 0, i = 0;
  while (i + 3 <= len) {
    uint32_t v = ((uint32_t)p[i] << 16) | ((uint32_t)p[i+1] << 8) | p[i+2];
    out[o++] = T[v >> 18]; out[o++] = T[(v >> 12) & 63]; out[o++] = T[(v >> 6) & 63]; out[o++] = T[v & 63];
    i += 3;
  }
  if (len - i == 1) {
    uint32_t v = (uint32_t)p[i] << 16;
    out[o++] = T[v >> 18]; out[o++] = T[(v >> 12) & 63]; out[o++] = '='; out[o++] = '=';
  } else if (len - i == 2) {
    uint32_t v = ((uint32_t)p[i] << 16) | ((uint32_t)p[i+1] << 8);
    out[o++] = T[v >> 18]; out[o++] = T[(v >> 12) & 63]; out[o++] = T[(v >> 6) & 63]; out[o++] = '=';
  }
  out[o] = 0;
  return o;
}

static int val(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

long bl_base64_decode(const char *in, size_t len, uint8_t *out) {
  if (len % 4) return -1;
  size_t o = 0;
  for (size_t i = 0; i < len; i += 4) {
    int a = val(in[i]), b = val(in[i+1]);
    int pad2 = in[i+2] == '=', pad3 = in[i+3] == '=';
    int c = pad2 ? 0 : val(in[i+2]), d = pad3 ? 0 : val(in[i+3]);
    if (a < 0 || b < 0 || c < 0 || d < 0) return -1;
    if ((pad2 || pad3) && i + 4 != len) return -1;
    if (pad2 && !pad3) return -1;
    uint32_t v = ((uint32_t)a << 18) | ((uint32_t)b << 12) | ((uint32_t)c << 6) | (uint32_t)d;
    out[o++] = (uint8_t)(v >> 16);
    if (!pad2) out[o++] = (uint8_t)(v >> 8);
    if (!pad3) out[o++] = (uint8_t)v;
  }
  return (long)o;
}
