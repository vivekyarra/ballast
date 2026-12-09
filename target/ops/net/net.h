/* Ballast net: tiny dependency-free HTTP/1.1 + WebSocket (RFC 6455) server.
 * Portable C11 + POSIX only (poll, non-blocking sockets). Single threaded. */
#ifndef BL_NET_H
#define BL_NET_H
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct bl_srv bl_srv_t;
typedef struct bl_conn bl_conn_t;

typedef struct {
  void (*on_ws_open)(bl_conn_t *c, const char *path, void *u);
  void (*on_ws_text)(bl_conn_t *c, const char *msg, size_t len, void *u);
  void (*on_ws_close)(bl_conn_t *c, void *u);
  /* return 1 if handled (reply sent), 0 to fall back to static files */
  int (*on_http)(bl_conn_t *c, const char *method, const char *path, void *u);
} bl_srv_cb_t;

/* port 0 = pick an ephemeral port (see bl_srv_port). static_root may be NULL. */
bl_srv_t *bl_srv_create(int port, const char *static_root, bl_srv_cb_t *cb, void *user);
int  bl_srv_poll(bl_srv_t *s, int timeout_ms);               /* process I/O once; #events or -1 */
int  bl_ws_send(bl_conn_t *c, const char *text, size_t len); /* queue a text frame; non-blocking; -1 on failure (conn dropped if queue overflows) */
void bl_ws_broadcast(bl_srv_t *s, const char *path, const char *text, size_t len); /* path NULL = every WS conn */
int  bl_http_reply(bl_conn_t *c, int status, const char *ctype, const char *body, size_t len);
int  bl_http_redirect(bl_conn_t *c, const char *location);
const char *bl_conn_path(bl_conn_t *c);   /* request path, query string stripped */
void *bl_conn_user(bl_conn_t *c);
void  bl_conn_set_user(bl_conn_t *c, void *p);
void  bl_srv_destroy(bl_srv_t *s);

/* additions */
int         bl_srv_port(bl_srv_t *s);      /* actual listening port */
const char *bl_conn_query(bl_conn_t *c);   /* query string after '?', "" if none (max 255 chars) */
void        bl_ws_close(bl_conn_t *c, int code); /* send close frame, drop after flush */

/* ---- tiny JSON helpers ---- */
typedef struct { char *buf; size_t len, cap; int first; } bl_jw_t; /* growable writer; buf always NUL terminated */
void bl_jw_init(bl_jw_t *w); void bl_jw_free(bl_jw_t *w);
void bl_jw_obj_begin(bl_jw_t *w); void bl_jw_obj_end(bl_jw_t *w);
void bl_jw_arr_begin(bl_jw_t *w, const char *key);  /* key NULL: array as array element / top level */
void bl_jw_arr_end(bl_jw_t *w);
void bl_jw_key_str(bl_jw_t *w, const char *key, const char *v);
void bl_jw_key_num(bl_jw_t *w, const char *key, double v);   /* integers exact, |v| >= 1e5 %.15g, else %.6g; NaN/inf -> null */
void bl_jw_key_bool(bl_jw_t *w, const char *key, int v);
void bl_jw_num(bl_jw_t *w, double v);                        /* array element */
void bl_jw_obj_in_arr_begin(bl_jw_t *w);                     /* object as array element */
/* additions */
void bl_jw_obj_key_begin(bl_jw_t *w, const char *key);       /* "key":{ ... close with bl_jw_obj_end */
void bl_jw_key_int(bl_jw_t *w, const char *key, long long v);/* exact integers (counters) */
void bl_jw_key_raw(bl_jw_t *w, const char *key, const char *json); /* pre-built JSON value */
void bl_jw_str(bl_jw_t *w, const char *v);                   /* array element string */
void bl_jw_int(bl_jw_t *w, long long v);                     /* array element integer */

/* Reader: looks up a key in the top-level object; "a.b" descends into nested objects. */
int  bl_json_get_str(const char *json, const char *key, char *out, size_t n); /* 1 if found */
int  bl_json_get_num(const char *json, const char *key, double *out);
int  bl_json_get_bool(const char *json, const char *key, int *out);

#ifdef __cplusplus
}
#endif
#endif
