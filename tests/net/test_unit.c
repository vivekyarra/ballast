#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "net.h"
#include "net_int.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail, g_cur;
#define CHECK(c) do { if (!(c)) { printf("  check failed (line %d): %s\n", __LINE__, #c); g_cur++; } } while (0)
#define CHECK_STR(a, b) do { const char *a_ = (a), *b_ = (b); if (strcmp(a_, b_)) { \
  printf("  line %d: got \"%s\" expected \"%s\"\n", __LINE__, a_, b_); g_cur++; } } while (0)
#define RUN(f) do { g_cur = 0; f(); printf("%s %s\n", g_cur ? "FAIL" : "PASS", #f); g_fail += g_cur ? 1 : 0; } while (0)

static void hex(const uint8_t *d, char *o) { for (int i = 0; i < 20; i++) sprintf(o + 2 * i, "%02x", d[i]); }

static void sha1_vectors(void) {
  uint8_t d[20]; char h[41];
  bl_sha1("abc", 3, d); hex(d, h); CHECK_STR(h, "a9993e364706816aba3e25717850c26c9cd0d89d");
  bl_sha1("", 0, d); hex(d, h); CHECK_STR(h, "da39a3ee5e6b4b0d3255bfef95601890afd80709");
  const char *m = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
  bl_sha1(m, strlen(m), d); hex(d, h); CHECK_STR(h, "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
  char *big = (char *)malloc(1000000); memset(big, 'a', 1000000);
  bl_sha1(big, 1000000, d); hex(d, h); CHECK_STR(h, "34aa973cd4c4daa4f61eeb2bdbad27316534016f");
  free(big);
}

static void base64_vectors(void) {
  static const char *pt[] = {"", "f", "fo", "foo", "foob", "fooba", "foobar"};
  static const char *en[] = {"", "Zg==", "Zm8=", "Zm9v", "Zm9vYg==", "Zm9vYmE=", "Zm9vYmFy"};
  for (int i = 0; i < 7; i++) {
    char o[32]; uint8_t b[32];
    size_t n = bl_base64_encode(pt[i], strlen(pt[i]), o);
    CHECK_STR(o, en[i]); CHECK(n == strlen(en[i]));
    long d = bl_base64_decode(en[i], strlen(en[i]), b);
    CHECK(d == (long)strlen(pt[i])); CHECK(d >= 0 && memcmp(b, pt[i], (size_t)d) == 0);
  }
  uint8_t b[8];
  CHECK(bl_base64_decode("Zm9", 3, b) == -1);
  CHECK(bl_base64_decode("Zm9!", 4, b) == -1);
}

static void ws_handshake_key(void) {
  char out[29];
  bl_ws_accept_key("dGhlIHNhbXBsZSBub25jZQ==", out);
  CHECK_STR(out, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
}

static void json_writer(void) {
  bl_jw_t w; bl_jw_init(&w);
  bl_jw_obj_begin(&w);
  bl_jw_key_str(&w, "t", "telemetry");
  bl_jw_key_num(&w, "p_mw", 96.2);
  bl_jw_key_num(&w, "bad", NAN);
  bl_jw_key_num(&w, "inf", INFINITY);
  bl_jw_key_bool(&w, "alarm", 1);
  bl_jw_key_int(&w, "samples", 123456789012LL);
  bl_jw_arr_begin(&w, "amp"); bl_jw_num(&w, 0.1); bl_jw_num(&w, 2); bl_jw_num(&w, -3.5e10); bl_jw_arr_end(&w);
  bl_jw_arr_begin(&w, "racks");
  bl_jw_obj_in_arr_begin(&w); bl_jw_key_num(&w, "id", 0); bl_jw_key_bool(&w, "online", 0); bl_jw_obj_end(&w);
  bl_jw_obj_in_arr_begin(&w); bl_jw_key_str(&w, "name", "a\"b\\c\n\x01"); bl_jw_obj_end(&w);
  bl_jw_arr_end(&w);
  bl_jw_obj_key_begin(&w, "counters"); bl_jw_key_int(&w, "lost", 0);
  bl_jw_obj_key_begin(&w, "deep"); bl_jw_arr_begin(&w, "e"); bl_jw_arr_end(&w); bl_jw_obj_end(&w);
  bl_jw_obj_end(&w);
  bl_jw_key_raw(&w, "raw", "[1,2]");
  bl_jw_arr_begin(&w, "names"); bl_jw_str(&w, "x"); bl_jw_int(&w, 7); bl_jw_arr_begin(&w, NULL); bl_jw_num(&w, 1); bl_jw_arr_end(&w); bl_jw_arr_end(&w);
  bl_jw_obj_end(&w);
  CHECK_STR(w.buf,
    "{\"t\":\"telemetry\",\"p_mw\":96.2,\"bad\":null,\"inf\":null,\"alarm\":true,\"samples\":123456789012,"
    "\"amp\":[0.1,2,-35000000000],\"racks\":[{\"id\":0,\"online\":false},{\"name\":\"a\\\"b\\\\c\\n\\u0001\"}],"
    "\"counters\":{\"lost\":0,\"deep\":{\"e\":[]}},\"raw\":[1,2],\"names\":[\"x\",7,[1]]}");
  /* grows past initial capacity */
  bl_jw_free(&w); bl_jw_init(&w);
  bl_jw_arr_begin(&w, NULL);
  for (int i = 0; i < 20000; i++) bl_jw_num(&w, i * 0.5);
  bl_jw_arr_end(&w);
  CHECK(w.len > 100000 && w.buf[w.len] == 0 && w.buf[0] == '[' && w.buf[w.len - 1] == ']');
  bl_jw_free(&w);
}


/* numbers: counters and epoch-ms timestamps must survive exactly (was %.6g everywhere) */
static void json_numbers(void) {
  bl_jw_t w; bl_jw_init(&w);
  bl_jw_arr_begin(&w, NULL);
  bl_jw_num(&w, 2402327); bl_jw_num(&w, 1796843000123.0); bl_jw_num(&w, 1796843000123.25);
  bl_jw_num(&w, 0.980123456); bl_jw_num(&w, -12.5);
  bl_jw_arr_end(&w);
  CHECK_STR(w.buf, "[2402327,1796843000123,1796843000123.25,0.980123,-12.5]");
  bl_jw_free(&w);
}

static void json_reader(void) {
  const char *j = "{ \"t\" : \"hello\", \"name\":\"Pixel \\\"7\\\" \\u00e9\\ud83d\\ude00\", \"n\": -12.5e1, \"on\":true,"
                  " \"off\":false, \"arr\":[{\"n\":99,\"t\":\"no\"}, 3], \"caps\":{\"webgpu\":true,\"n\":5}, \"s\":\"x,}\" , \"z\":null}";
  char s[64]; double d; int b;
  CHECK(bl_json_get_str(j, "t", s, sizeof s)); CHECK_STR(s, "hello");
  CHECK(bl_json_get_str(j, "name", s, sizeof s)); CHECK_STR(s, "Pixel \"7\" \xc3\xa9\xf0\x9f\x98\x80");
  CHECK(bl_json_get_num(j, "n", &d)); CHECK(d == -125.0);   /* top-level n, not arr[0].n or caps.n */
  CHECK(bl_json_get_bool(j, "on", &b) && b == 1);
  CHECK(bl_json_get_bool(j, "off", &b) && b == 0);
  CHECK(bl_json_get_bool(j, "caps.webgpu", &b) && b == 1);
  CHECK(bl_json_get_num(j, "caps.n", &d) && d == 5);
  CHECK(bl_json_get_str(j, "s", s, sizeof s)); CHECK_STR(s, "x,}");
  CHECK(!bl_json_get_str(j, "missing", s, sizeof s));
  CHECK(!bl_json_get_num(j, "t", &d));        /* wrong type */
  CHECK(!bl_json_get_str(j, "n", s, sizeof s));
  CHECK(!bl_json_get_bool(j, "z", &b));
  char small[4];
  CHECK(bl_json_get_str(j, "name", small, sizeof small)); CHECK(strlen(small) == 3);
  CHECK(bl_json_get_num("{\"mode\":\"ACTIVE\",\"depth_pu\":0.7,\"dur_ms\":200}", "dur_ms", &d) && d == 200);
  CHECK(!bl_json_get_num("not json", "a", &d));
  CHECK(!bl_json_get_str("{\"a\":\"unterminated", "a", s, sizeof s));
  /* writer -> reader roundtrip */
  bl_jw_t w; bl_jw_init(&w);
  bl_jw_obj_begin(&w); bl_jw_key_str(&w, "k", "line\nbreak\ttab\"q\""); bl_jw_key_num(&w, "v", 0.25); bl_jw_obj_end(&w);
  char r[64];
  CHECK(bl_json_get_str(w.buf, "k", r, sizeof r)); CHECK_STR(r, "line\nbreak\ttab\"q\"");
  CHECK(bl_json_get_num(w.buf, "v", &d) && d == 0.25);
  bl_jw_free(&w);
}

int main(void) {
  RUN(sha1_vectors);
  RUN(base64_vectors);
  RUN(ws_handshake_key);
  RUN(json_writer);
  RUN(json_numbers);
  RUN(json_reader);
  printf(g_fail ? "UNIT: FAIL (%d)\n" : "UNIT: ALL PASS\n", g_fail);
  return g_fail ? 1 : 0;
}
