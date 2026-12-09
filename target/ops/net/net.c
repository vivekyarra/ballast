#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "net.h"
#include "net_int.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifdef MSG_NOSIGNAL
#define BL_SEND_FLAGS MSG_NOSIGNAL
#else
#define BL_SEND_FLAGS 0
#endif

#define MAX_CONNS      256
#define HDR_MAX        16384
#define WS_MAX_MSG     (1u << 20)   /* largest accepted incoming message */
#define WS_OUT_LIMIT   (1u << 20)   /* per-connection WS output queue bound */
#define HTTP_OUT_LIMIT (16u << 20)
#define IDLE_MS        30000        /* non-WS connection with no progress */
#define FILE_CHUNK     65536
#define READ_CHUNK     65536

struct bl_conn {
  bl_srv_t *srv;
  int fd;
  int is_ws, opened, notified, dead, closing, head_only;
  unsigned char *in; size_t in_len, in_cap;
  unsigned char *out; size_t out_len, out_off, out_cap;
  unsigned char *msg; size_t msg_len, msg_cap; int msg_active, msg_text;
  int file_fd;
  char path[512];
  char query[256];
  void *user;
  long long last_ms;
};

struct bl_srv {
  int lfd, port;
  char *root;
  bl_srv_cb_t cb;
  void *user;
  bl_conn_t **conns; size_t nconns, capconns;
  struct pollfd *pfds; size_t cappfds;
};

static long long now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void set_nonblock(int fd) {
  int fl = fcntl(fd, F_GETFL, 0);
  if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  fcntl(fd, F_SETFD, FD_CLOEXEC);
}

/* ---------------- accept key ---------------- */
void bl_ws_accept_key(const char *key, char out[29]) {
  static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  char buf[160];
  size_t kl = strlen(key);
  if (kl > 100) kl = 100;
  memcpy(buf, key, kl);
  memcpy(buf + kl, guid, sizeof guid - 1);
  uint8_t h[20];
  bl_sha1(buf, kl + sizeof guid - 1, h);
  bl_base64_encode(h, 20, out);
}

/* ---------------- output queue ---------------- */
static int out_append(bl_conn_t *c, const void *data, size_t n) {
  if (c->out_len + n > c->out_cap) {
    if (c->out_off > 0) {
      memmove(c->out, c->out + c->out_off, c->out_len - c->out_off);
      c->out_len -= c->out_off; c->out_off = 0;
    }
    if (c->out_len + n > c->out_cap) {
      size_t nc = c->out_cap ? c->out_cap : 4096;
      while (nc < c->out_len + n) nc *= 2;
      unsigned char *nb = (unsigned char *)realloc(c->out, nc);
      if (!nb) return -1;
      c->out = nb; c->out_cap = nc;
    }
  }
  if (n) memcpy(c->out + c->out_len, data, n);
  c->out_len += n;
  return 0;
}
static size_t out_pending(const bl_conn_t *c) { return c->out_len - c->out_off; }

static void file_close(bl_conn_t *c) {
  if (c->file_fd >= 0) { close(c->file_fd); c->file_fd = -1; }
}

static void refill(bl_conn_t *c) {
  if (c->out_cap - c->out_len < FILE_CHUNK) {
    size_t nc = c->out_len + FILE_CHUNK;
    unsigned char *nb = (unsigned char *)realloc(c->out, nc);
    if (!nb) { c->dead = 1; return; }
    c->out = nb; c->out_cap = nc;
  }
  ssize_t n = read(c->file_fd, c->out + c->out_len, FILE_CHUNK);
  if (n > 0) c->out_len += (size_t)n;
  else { if (n < 0) c->dead = 1; file_close(c); }
}

static void conn_flush(bl_conn_t *c) {
  while (!c->dead) {
    if (out_pending(c) == 0) {
      c->out_len = c->out_off = 0;
      if (c->file_fd >= 0) { refill(c); continue; }
      if (c->out_cap > (1u << 20)) { free(c->out); c->out = NULL; c->out_cap = 0; }
      if (c->closing) c->dead = 1;
      return;
    }
    ssize_t n = send(c->fd, c->out + c->out_off, out_pending(c), BL_SEND_FLAGS);
    if (n > 0) { c->out_off += (size_t)n; c->last_ms = now_ms(); continue; }
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
    c->dead = 1;
    return;
  }
}

/* ---------------- HTTP replies ---------------- */
static const char *reason(int s) {
  switch (s) {
    case 101: return "Switching Protocols";
    case 200: return "OK";
    case 204: return "No Content";
    case 301: return "Moved Permanently";
    case 302: return "Found";
    case 304: return "Not Modified";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 414: return "URI Too Long";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    default: return "Status";
  }
}

/* queue status line + headers; returns 0 on success */
static int put_head(bl_conn_t *c, int status, const char *ctype, size_t len, const char *location) {
  char h[1280];
  int n = snprintf(h, sizeof h,
      "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
      "Access-Control-Allow-Origin: *\r\nCache-Control: no-cache\r\n%s%s%s"
      "Connection: close\r\n\r\n",
      status, reason(status), ctype ? ctype : "application/octet-stream", len,
      location ? "Location: " : "", location ? location : "", location ? "\r\n" : "");
  if (n < 0 || (size_t)n >= sizeof h) return -1;
  return out_append(c, h, (size_t)n);
}

static int reply_ex(bl_conn_t *c, int status, const char *ctype, const char *body, size_t len, const char *location) {
  if (!c || c->dead || c->is_ws || c->closing) return -1;
  if (len > HTTP_OUT_LIMIT) len = 0;
  if (put_head(c, status, ctype, len, location) < 0) { c->dead = 1; return -1; }
  if (!c->head_only && len && out_append(c, body, len) < 0) { c->dead = 1; return -1; }
  c->closing = 1;
  conn_flush(c);
  return 0;
}

int bl_http_reply(bl_conn_t *c, int status, const char *ctype, const char *body, size_t len) {
  return reply_ex(c, status, ctype, body, len, NULL);
}
int bl_http_redirect(bl_conn_t *c, const char *location) {
  static const char body[] = "Redirecting\n";
  if (!location || strlen(location) > 700) return -1;
  return reply_ex(c, 302, "text/plain", body, sizeof body - 1, location);
}

/* ---------------- static files ---------------- */
static const char *mime_for(const char *path) {
  const char *slash = strrchr(path, '/');
  const char *dot = strrchr(path, '.');
  if (!dot || (slash && dot < slash)) return "application/octet-stream";
  static const struct { const char *ext, *type; } t[] = {
    {".html", "text/html; charset=utf-8"}, {".htm", "text/html; charset=utf-8"},
    {".js", "application/javascript"}, {".mjs", "application/javascript"},
    {".css", "text/css"}, {".json", "application/json"},
    {".png", "image/png"}, {".svg", "image/svg+xml"}, {".ico", "image/x-icon"},
    {".jpg", "image/jpeg"}, {".jpeg", "image/jpeg"}, {".wasm", "application/wasm"},
    {".cfg", "text/plain"}, {".dat", "text/plain"}, {".txt", "text/plain"},
  };
  for (size_t i = 0; i < sizeof t / sizeof t[0]; i++)
    if (strcasecmp(dot, t[i].ext) == 0) return t[i].type;
  return "application/octet-stream";
}

static int hexv(int c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}
static int url_decode(const char *s, char *out, size_t n) {
  size_t o = 0;
  for (; *s; s++) {
    int ch = (unsigned char)*s;
    if (ch == '%') {
      int a = hexv(s[1]), b = a < 0 ? -1 : hexv(s[2]);
      if (a < 0 || b < 0) return -1;
      ch = a * 16 + b;
      if (ch == 0) return -1;
      s += 2;
    }
    if (o + 1 >= n) return -1;
    out[o++] = (char)ch;
  }
  out[o] = 0;
  return 0;
}

static void err_reply(bl_conn_t *c, int status) {
  char b[64];
  int n = snprintf(b, sizeof b, "%d %s\n", status, reason(status));
  bl_http_reply(c, status, "text/plain", b, (size_t)n);
}

static void serve_static(bl_conn_t *c, const char *method) {
  if (strcmp(method, "GET") != 0 && strcmp(method, "HEAD") != 0) { err_reply(c, 405); return; }
  if (!c->srv->root) { err_reply(c, 404); return; }
  char dec[512];
  if (url_decode(c->path, dec, sizeof dec) < 0 || dec[0] != '/') { err_reply(c, 400); return; }
  if (strstr(dec, "..") || strchr(dec, '\\')) { err_reply(c, 403); return; }
  size_t l = strlen(dec);
  if (dec[l - 1] == '/') {
    if (l + 10 >= sizeof dec) { err_reply(c, 404); return; }
    strcpy(dec + l, "index.html");
  }
  char full[1100];
  int n = snprintf(full, sizeof full, "%s%s", c->srv->root, dec);
  if (n < 0 || (size_t)n >= sizeof full) { err_reply(c, 404); return; }
  int fd = open(full, O_RDONLY | O_CLOEXEC);
  struct stat st;
  if (fd < 0) { err_reply(c, 404); return; }
  if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) { close(fd); err_reply(c, 404); return; }
  if (put_head(c, 200, mime_for(dec), (size_t)st.st_size, NULL) < 0) { close(fd); c->dead = 1; return; }
  if (c->head_only || st.st_size == 0) close(fd); else c->file_fd = fd;
  c->closing = 1;
  conn_flush(c);
}

/* ---------------- WebSocket output ---------------- */
static int ws_queue(bl_conn_t *c, int op, const void *data, size_t len) {
  uint8_t h[10];
  size_t hn = 0;
  h[hn++] = (uint8_t)(0x80 | op);
  if (len < 126) h[hn++] = (uint8_t)len;
  else if (len <= 65535) { h[hn++] = 126; h[hn++] = (uint8_t)(len >> 8); h[hn++] = (uint8_t)len; }
  else { h[hn++] = 127; for (int i = 7; i >= 0; i--) h[hn++] = (uint8_t)((uint64_t)len >> (8 * i)); }
  if (out_pending(c) + hn + len > WS_OUT_LIMIT) { c->dead = 1; return -1; } /* slow client: drop */
  if (out_append(c, h, hn) < 0 || out_append(c, data, len) < 0) { c->dead = 1; return -1; }
  return 0;
}

int bl_ws_send(bl_conn_t *c, const char *text, size_t len) {
  if (!c || c->dead || !c->is_ws || c->closing) return -1;
  if (ws_queue(c, 0x1, text, len) < 0) return -1;
  conn_flush(c);
  return c->dead ? -1 : 0;
}

void bl_ws_close(bl_conn_t *c, int code) {
  if (!c || c->dead || !c->is_ws || c->closing) return;
  uint8_t p[2] = {(uint8_t)(code >> 8), (uint8_t)code};
  ws_queue(c, 0x8, p, 2);
  c->closing = 1;
  conn_flush(c);
}

void bl_ws_broadcast(bl_srv_t *s, const char *path, const char *text, size_t len) {
  if (!s) return;
  for (size_t i = 0; i < s->nconns; i++) {
    bl_conn_t *c = s->conns[i];
    if (!c->is_ws || !c->opened || c->dead || c->closing) continue;
    if (path && strcmp(path, c->path) != 0) continue;
    bl_ws_send(c, text, len);
  }
}

/* ---------------- WebSocket input ---------------- */
static void consume(bl_conn_t *c, size_t k) {
  if (k >= c->in_len) c->in_len = 0;
  else { memmove(c->in, c->in + k, c->in_len - k); c->in_len -= k; }
  c->in[c->in_len] = 0;
}

static int msg_append(bl_conn_t *c, const uint8_t *p, size_t n) {
  if (c->msg_len + n > WS_MAX_MSG) return -1;
  if (c->msg_len + n + 1 > c->msg_cap) {
    size_t nc = c->msg_cap ? c->msg_cap : 1024;
    while (nc < c->msg_len + n + 1) nc *= 2;
    unsigned char *nb = (unsigned char *)realloc(c->msg, nc);
    if (!nb) return -1;
    c->msg = nb; c->msg_cap = nc;
  }
  if (n) memcpy(c->msg + c->msg_len, p, n);
  c->msg_len += n;
  return 0;
}

static void ws_fail(bl_conn_t *c, int code) { bl_ws_close(c, code); }

static void deliver(bl_conn_t *c) {
  c->msg[c->msg_len] = 0;
  if (c->msg_text && c->srv->cb.on_ws_text)
    c->srv->cb.on_ws_text(c, (const char *)c->msg, c->msg_len, c->srv->user);
  c->msg_len = 0;
  c->msg_active = 0;
  if (c->msg_cap > (256u << 10)) { free(c->msg); c->msg = NULL; c->msg_cap = 0; }
}

static void process_ws(bl_conn_t *c) {
  size_t pos = 0;
  while (!c->dead && !c->closing) {
    size_t avail = c->in_len - pos;
    if (avail < 2) break;
    uint8_t *p = c->in + pos;
    int fin = p[0] & 0x80, rsv = p[0] & 0x70, op = p[0] & 0x0f, masked = p[1] & 0x80;
    uint64_t len = p[1] & 0x7f;
    size_t hl = 2;
    if (len == 126) { if (avail < 4) break; len = ((uint64_t)p[2] << 8) | p[3]; hl = 4; }
    else if (len == 127) {
      if (avail < 10) break;
      len = 0;
      for (int i = 0; i < 8; i++) len = (len << 8) | p[2 + i];
      hl = 10;
    }
    if (rsv || !masked) { ws_fail(c, 1002); break; }
    if (op >= 8 && (len > 125 || !fin)) { ws_fail(c, 1002); break; }
    if (len > WS_MAX_MSG) { ws_fail(c, 1009); break; }
    size_t flen = (size_t)len;
    if (avail < hl + 4 + flen) break;
    uint8_t *mk = p + hl, *pl = p + hl + 4;
    for (size_t i = 0; i < flen; i++) pl[i] ^= mk[i & 3];
    pos += hl + 4 + flen;
    switch (op) {
      case 0x0: case 0x1: case 0x2:
        if (op == 0) { if (!c->msg_active) { ws_fail(c, 1002); break; } }
        else {
          if (c->msg_active) { ws_fail(c, 1002); break; }
          c->msg_len = 0; c->msg_text = (op == 1); c->msg_active = 1;
        }
        if (msg_append(c, pl, flen) < 0) { ws_fail(c, 1009); break; }
        if (fin) deliver(c);
        break;
      case 0x8: {
        uint8_t code[2] = {0x03, 0xE8};
        if (flen >= 2) { code[0] = pl[0]; code[1] = pl[1]; }
        ws_queue(c, 0x8, code, 2);
        c->closing = 1;
        conn_flush(c);
        break;
      }
      case 0x9:
        if (ws_queue(c, 0xA, pl, flen) == 0) conn_flush(c);
        break;
      case 0xA: break;
      default: ws_fail(c, 1002); break;
    }
  }
  if (pos) consume(c, pos);
}

/* ---------------- HTTP request parsing ---------------- */
static int ci_contains(const char *hay, const char *needle) {
  size_t nl = strlen(needle);
  for (; *hay; hay++) if (strncasecmp(hay, needle, nl) == 0) return 1;
  return 0;
}

static int hdr_find(const char *h, const char *name, char *out, size_t n) {
  size_t nl = strlen(name);
  const char *p = strstr(h, "\r\n");
  while (p) {
    p += 2;
    if (strncasecmp(p, name, nl) == 0 && p[nl] == ':') {
      p += nl + 1;
      while (*p == ' ' || *p == '\t') p++;
      const char *e = p;
      while (*e && *e != '\r') e++;
      while (e > p && (e[-1] == ' ' || e[-1] == '\t')) e--;
      size_t l = (size_t)(e - p);
      if (l >= n) l = n - 1;
      memcpy(out, p, l); out[l] = 0;
      return 1;
    }
    p = strstr(p, "\r\n");
  }
  return 0;
}

static void handle_request(bl_conn_t *c, const char *h) {
  char method[16];
  const char *eol = strstr(h, "\r\n");
  if (!eol) eol = h + strlen(h);
  const char *sp1 = memchr(h, ' ', (size_t)(eol - h));
  if (!sp1) { err_reply(c, 400); return; }
  const char *t = sp1 + 1;
  const char *sp2 = memchr(t, ' ', (size_t)(eol - t));
  if (!sp2 || (size_t)(eol - sp2) < 9 || strncmp(sp2 + 1, "HTTP/1.", 7) != 0) { err_reply(c, 400); return; }
  size_t ml = (size_t)(sp1 - h), tl = (size_t)(sp2 - t);
  if (ml == 0 || ml >= sizeof method) { err_reply(c, 400); return; }
  memcpy(method, h, ml); method[ml] = 0;
  const char *q = memchr(t, '?', tl);
  size_t pl = q ? (size_t)(q - t) : tl;
  if (pl >= sizeof c->path || pl == 0 || t[0] != '/') { err_reply(c, pl ? 414 : 400); return; }
  memcpy(c->path, t, pl); c->path[pl] = 0;
  c->query[0] = 0;
  if (q) {
    size_t ql = tl - pl - 1;
    if (ql >= sizeof c->query) ql = sizeof c->query - 1;
    memcpy(c->query, q + 1, ql); c->query[ql] = 0;
  }
  c->head_only = strcmp(method, "HEAD") == 0;

  char val[160];
  if (hdr_find(h, "Upgrade", val, sizeof val) && ci_contains(val, "websocket")) {
    char key[128];
    if (strcmp(method, "GET") != 0 || !hdr_find(h, "Sec-WebSocket-Key", key, sizeof key) || !key[0]) {
      err_reply(c, 400); return;
    }
    char acc[29], resp[256];
    bl_ws_accept_key(key, acc);
    int n = snprintf(resp, sizeof resp,
        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Accept: %s\r\n\r\n", acc);
    if (out_append(c, resp, (size_t)n) < 0) { c->dead = 1; return; }
    c->is_ws = 1; c->opened = 1;
    conn_flush(c);
    if (!c->dead && c->srv->cb.on_ws_open) c->srv->cb.on_ws_open(c, c->path, c->srv->user);
    return;
  }

  int handled = 0;
  if (c->srv->cb.on_http) handled = c->srv->cb.on_http(c, method, c->path, c->srv->user);
  if (c->dead) return;
  if (handled) {
    if (!c->closing) { c->closing = 1; conn_flush(c); }
    return;
  }
  serve_static(c, method);
}

static void process_http(bl_conn_t *c) {
  size_t hend = (size_t)-1;
  for (size_t i = 0; i + 3 < c->in_len; i++)
    if (c->in[i] == '\r' && c->in[i+1] == '\n' && c->in[i+2] == '\r' && c->in[i+3] == '\n') { hend = i; break; }
  if (hend == (size_t)-1) {
    if (c->in_len > HDR_MAX) err_reply(c, 431);
    return;
  }
  c->in[hend] = 0;
  handle_request(c, (const char *)c->in);
  consume(c, hend + 4);
  if (c->is_ws) process_ws(c);
  else if (c->in_len) { c->in_len = 0; c->in[0] = 0; }
}

static void conn_read(bl_conn_t *c) {
  if (c->in_cap - c->in_len < READ_CHUNK + 1) {
    size_t nc = c->in_len + READ_CHUNK + 1;
    unsigned char *nb = (unsigned char *)realloc(c->in, nc);
    if (!nb) { c->dead = 1; return; }
    c->in = nb; c->in_cap = nc;
  }
  ssize_t n = recv(c->fd, c->in + c->in_len, READ_CHUNK, 0);
  if (n > 0) {
    c->in_len += (size_t)n;
    c->in[c->in_len] = 0;
    c->last_ms = now_ms();
    if (c->is_ws) process_ws(c); else process_http(c);
    if (c->in_len == 0 && c->in_cap > (256u << 10)) { free(c->in); c->in = NULL; c->in_cap = 0; }
  } else if (n == 0) {
    c->dead = 1;
  } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
    c->dead = 1;
  }
}

/* ---------------- server ---------------- */
bl_srv_t *bl_srv_create(int port, const char *static_root, bl_srv_cb_t *cb, void *user) {
  signal(SIGPIPE, SIG_IGN);
  bl_srv_t *s = (bl_srv_t *)calloc(1, sizeof *s);
  if (!s) return NULL;
  if (cb) s->cb = *cb;
  s->user = user;
  if (static_root) {
    s->root = strdup(static_root);
    if (!s->root) { free(s); return NULL; }
    size_t l = strlen(s->root);
    while (l > 1 && s->root[l - 1] == '/') s->root[--l] = 0;
  }
  s->lfd = socket(AF_INET, SOCK_STREAM, 0);
  if (s->lfd < 0) goto fail;
  int one = 1;
  setsockopt(s->lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  struct sockaddr_in a;
  memset(&a, 0, sizeof a);
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_ANY);
  a.sin_port = htons((unsigned short)port);
  if (bind(s->lfd, (struct sockaddr *)&a, sizeof a) < 0) goto fail;
  if (listen(s->lfd, 128) < 0) goto fail;
  set_nonblock(s->lfd);
  socklen_t al = sizeof a;
  if (getsockname(s->lfd, (struct sockaddr *)&a, &al) == 0) s->port = ntohs(a.sin_port);
  return s;
fail:
  if (s->lfd >= 0) close(s->lfd);
  free(s->root); free(s);
  return NULL;
}

int bl_srv_port(bl_srv_t *s) { return s ? s->port : -1; }

static void notify_close(bl_conn_t *c) {
  if (c->opened && !c->notified) {
    c->notified = 1;
    if (c->srv->cb.on_ws_close) c->srv->cb.on_ws_close(c, c->srv->user);
  }
}

static void conn_free(bl_conn_t *c) {
  if (c->fd >= 0) close(c->fd);
  file_close(c);
  free(c->in); free(c->out); free(c->msg); free(c);
}

static void sweep(bl_srv_t *s) {
  for (size_t i = s->nconns; i-- > 0;) {
    bl_conn_t *c = s->conns[i];
    if (!c->dead) continue;
    notify_close(c);
    memmove(&s->conns[i], &s->conns[i + 1], (s->nconns - i - 1) * sizeof s->conns[0]);
    s->nconns--;
    conn_free(c);
  }
}

static void accept_new(bl_srv_t *s) {
  for (int k = 0; k < 64; k++) {
    int fd = accept(s->lfd, NULL, NULL);
    if (fd < 0) break;
    if (s->nconns >= MAX_CONNS) { close(fd); continue; }
    if (s->nconns == s->capconns) {
      size_t nc = s->capconns ? s->capconns * 2 : 64;
      bl_conn_t **nb = (bl_conn_t **)realloc(s->conns, nc * sizeof *nb);
      if (!nb) { close(fd); continue; }
      s->conns = nb; s->capconns = nc;
    }
    bl_conn_t *c = (bl_conn_t *)calloc(1, sizeof *c);
    if (!c) { close(fd); continue; }
    set_nonblock(fd);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    c->srv = s; c->fd = fd; c->file_fd = -1; c->last_ms = now_ms();
    s->conns[s->nconns++] = c;
  }
}

int bl_srv_poll(bl_srv_t *s, int timeout_ms) {
  if (!s) return -1;
  sweep(s);
  size_t n = s->nconns;
  if (s->cappfds < n + 1) {
    size_t nc = (n + 1) * 2;
    struct pollfd *nb = (struct pollfd *)realloc(s->pfds, nc * sizeof *nb);
    if (!nb) return -1;
    s->pfds = nb; s->cappfds = nc;
  }
  s->pfds[0].fd = s->lfd; s->pfds[0].events = POLLIN; s->pfds[0].revents = 0;
  for (size_t i = 0; i < n; i++) {
    bl_conn_t *c = s->conns[i];
    short ev = 0;
    if (!c->closing) ev |= POLLIN;
    if (out_pending(c) > 0 || c->file_fd >= 0) ev |= POLLOUT;
    s->pfds[i + 1].fd = c->fd; s->pfds[i + 1].events = ev; s->pfds[i + 1].revents = 0;
  }
  int r = poll(s->pfds, (nfds_t)(n + 1), timeout_ms);
  if (r < 0) return errno == EINTR ? 0 : -1;
  int events = 0;
  if (s->pfds[0].revents & POLLIN) { accept_new(s); events++; }
  long long now = now_ms();
  for (size_t i = 0; i < n; i++) {
    bl_conn_t *c = s->conns[i];
    short re = s->pfds[i + 1].revents;
    if (c->dead) continue;
    if (re) {
      events++;
      if (re & POLLNVAL) { c->dead = 1; continue; }
      if (re & POLLOUT) conn_flush(c);
      if (!c->dead && (re & (POLLIN | POLLHUP | POLLERR))) {
        if (!c->closing) conn_read(c);
        else if (re & (POLLHUP | POLLERR)) c->dead = 1;
      }
    }
    if (!c->dead && !c->is_ws && now - c->last_ms > IDLE_MS) c->dead = 1;
  }
  sweep(s);
  return events;
}

void bl_srv_destroy(bl_srv_t *s) {
  if (!s) return;
  for (size_t i = 0; i < s->nconns; i++) {
    bl_conn_t *c = s->conns[i];
    notify_close(c);
    conn_free(c);
  }
  if (s->lfd >= 0) close(s->lfd);
  free(s->conns); free(s->pfds); free(s->root); free(s);
}

const char *bl_conn_path(bl_conn_t *c) { return c ? c->path : ""; }
const char *bl_conn_query(bl_conn_t *c) { return c ? c->query : ""; }
void *bl_conn_user(bl_conn_t *c) { return c ? c->user : NULL; }
void bl_conn_set_user(bl_conn_t *c, void *p) { if (c) c->user = p; }
