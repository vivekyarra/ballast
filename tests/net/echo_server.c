/* Test server: echoes WS text, broadcasts on "bcast", floods /ws/slow on "flood".
 * usage: echo_server <port|0> [static_root]   (prints "PORT <n>" on stdout) */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "net.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { bl_srv_t *srv; long opens, closes; } state_t;
static volatile sig_atomic_t g_stop;
static void on_sig(int s) { (void)s; g_stop = 1; }

static void on_open(bl_conn_t *c, const char *path, void *u) {
  state_t *st = (state_t *)u;
  (void)c; (void)path;
  st->opens++;
}
static void on_close(bl_conn_t *c, void *u) { (void)c; ((state_t *)u)->closes++; }

static void on_text(bl_conn_t *c, const char *msg, size_t len, void *u) {
  state_t *st = (state_t *)u;
  if (len == 5 && !memcmp(msg, "flood", 5)) {
    size_t n = 65536;
    char *buf = (char *)malloc(n);
    if (!buf) return;
    memset(buf, 'x', n);
    for (int i = 0; i < 200; i++) bl_ws_broadcast(st->srv, "/ws/slow", buf, n);
    free(buf);
  } else if (len == 5 && !memcmp(msg, "bcast", 5)) {
    bl_ws_broadcast(st->srv, bl_conn_path(c), "B:bcast", 7);
  } else {
    bl_ws_send(c, msg, len);
  }
}

static int on_http(bl_conn_t *c, const char *method, const char *path, void *u) {
  state_t *st = (state_t *)u;
  (void)method;
  if (!strcmp(path, "/")) return bl_http_redirect(c, "/index.html") == 0;
  if (!strcmp(path, "/api/ping")) {
    bl_jw_t w; bl_jw_init(&w);
    bl_jw_obj_begin(&w); bl_jw_key_bool(&w, "ok", 1); bl_jw_key_str(&w, "q", bl_conn_query(c)); bl_jw_obj_end(&w);
    bl_http_reply(c, 200, "application/json", w.buf, w.len);
    bl_jw_free(&w);
    return 1;
  }
  if (!strcmp(path, "/api/stats")) {
    bl_jw_t w; bl_jw_init(&w);
    bl_jw_obj_begin(&w);
    bl_jw_key_int(&w, "opens", st->opens); bl_jw_key_int(&w, "closes", st->closes);
    bl_jw_obj_end(&w);
    bl_http_reply(c, 200, "application/json", w.buf, w.len);
    bl_jw_free(&w);
    return 1;
  }
  return 0;
}

int main(int argc, char **argv) {
  if (argc < 2) { fprintf(stderr, "usage: %s port [root]\n", argv[0]); return 2; }
  state_t st = {0};
  bl_srv_cb_t cb = {on_open, on_text, on_close, on_http};
  st.srv = bl_srv_create(atoi(argv[1]), argc > 2 ? argv[2] : NULL, &cb, &st);
  if (!st.srv) { perror("bl_srv_create"); return 1; }
  signal(SIGTERM, on_sig); signal(SIGINT, on_sig);
  printf("PORT %d\n", bl_srv_port(st.srv));
  fflush(stdout);
  while (!g_stop) if (bl_srv_poll(st.srv, 100) < 0) break;
  bl_srv_destroy(st.srv);
  return 0;
}
