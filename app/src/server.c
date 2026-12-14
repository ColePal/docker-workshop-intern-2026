// Workshop API: a dependency-free C port of server.ts, built as a static musl binary.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define BODY_LIMIT 10240
#define HEAD_LIMIT 16384
#define DISCARD_LIMIT (1 << 20)
#define MAX_DEPTH 512

typedef struct { char *p; size_t n, cap; } buf;

static void bput(buf *b, const void *s, size_t n) {
  if (b->n + n + 1 > b->cap) {
    size_t c = b->cap ? b->cap : 256;
    while (c < b->n + n + 1) c *= 2;
    if (!(b->p = realloc(b->p, c))) abort();
    b->cap = c;
  }
  memcpy(b->p + b->n, s, n);
  b->n += n;
  b->p[b->n] = 0;
}
static void bstr(buf *b, const char *s) { bput(b, s, strlen(s)); }
static void bch(buf *b, char c) { bput(b, &c, 1); }

/* ---------- JSON (JSON.parse / JSON.stringify semantics) ---------- */

enum { J_NULL, J_FALSE, J_TRUE, J_NUM, J_STR, J_ARR, J_OBJ };
typedef struct jv jv;
struct jv {
  int t;
  double num;
  char *s; size_t len;                 /* J_STR: WTF-8, so lone surrogates survive */
  size_t n, cap; char **keys; size_t *klens; jv **items;
};

static jv *jnew(int t) {
  jv *v = calloc(1, sizeof *v);
  if (!v) abort();
  v->t = t;
  return v;
}

static void jfree(jv *v) {
  if (!v) return;
  for (size_t i = 0; i < v->n; i++) {
    jfree(v->items[i]);
    if (v->keys) free(v->keys[i]);
  }
  free(v->items); free(v->keys); free(v->klens); free(v->s); free(v);
}

static jv *jget(const jv *o, const char *k) {
  size_t kl = strlen(k);
  for (size_t i = 0; o->t == J_OBJ && i < o->n; i++)
    if (o->klens[i] == kl && !memcmp(o->keys[i], k, kl)) return o->items[i];
  return NULL;
}

/* Appends to an array (k == NULL) or sets an object key; duplicate keys keep the last value. */
static void jadd(jv *c, char *k, size_t kl, jv *v) {
  if (k) for (size_t i = 0; i < c->n; i++)
    if (c->klens[i] == kl && !memcmp(c->keys[i], k, kl)) { jfree(c->items[i]); c->items[i] = v; free(k); return; }
  if (c->n == c->cap) {
    c->cap = c->cap ? c->cap * 2 : 4;
    if (!(c->items = realloc(c->items, c->cap * sizeof *c->items))) abort();
    if (c->t == J_OBJ && (!(c->keys = realloc(c->keys, c->cap * sizeof *c->keys)) ||
                          !(c->klens = realloc(c->klens, c->cap * sizeof *c->klens)))) abort();
  }
  if (k) { c->keys[c->n] = k; c->klens[c->n] = kl; }
  c->items[c->n++] = v;
}

static void utf8(buf *b, unsigned c) {
  unsigned char o[4]; int n;
  if (c < 0x80) { o[0] = c; n = 1; }
  else if (c < 0x800) { o[0] = 0xC0 | c >> 6; o[1] = 0x80 | (c & 63); n = 2; }
  else if (c < 0x10000) { o[0] = 0xE0 | c >> 12; o[1] = 0x80 | (c >> 6 & 63); o[2] = 0x80 | (c & 63); n = 3; }
  else { o[0] = 0xF0 | c >> 18; o[1] = 0x80 | (c >> 12 & 63); o[2] = 0x80 | (c >> 6 & 63); o[3] = 0x80 | (c & 63); n = 4; }
  bput(b, o, n);
}

/* Decodes bytes like Node's UTF-8 decoder: each invalid sequence becomes U+FFFD. */
static void sanitize(const unsigned char *s, size_t n, buf *out) {
  for (size_t i = 0; i < n;) {
    unsigned c = s[i], lo = 0x80, hi = 0xBF;
    int need;
    if (c < 0x80) { bch(out, c); i++; continue; }
    if (c >= 0xC2 && c <= 0xDF) need = 1;
    else if (c >= 0xE0 && c <= 0xEF) { need = 2; if (c == 0xE0) lo = 0xA0; if (c == 0xED) hi = 0x9F; }
    else if (c >= 0xF0 && c <= 0xF4) { need = 3; if (c == 0xF0) lo = 0x90; if (c == 0xF4) hi = 0x8F; }
    else { utf8(out, 0xFFFD); i++; continue; }
    size_t k = 1;
    for (; k <= (size_t)need && i + k < n && s[i + k] >= lo && s[i + k] <= hi; k++) lo = 0x80, hi = 0xBF;
    if (k == (size_t)need + 1) bput(out, s + i, k); else utf8(out, 0xFFFD);
    i += k;
  }
}

typedef struct { const char *p, *end; int depth; } jp;

static void ws(jp *j) {
  while (j->p < j->end && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r')) j->p++;
}

static int hex4(jp *j, unsigned *u) {
  if (j->end - j->p < 4) return 0;
  unsigned x = 0;
  for (int i = 0; i < 4; i++) {
    char c = j->p[i];
    x <<= 4;
    if (c >= '0' && c <= '9') x |= c - '0';
    else if (c >= 'a' && c <= 'f') x |= c - 'a' + 10;
    else if (c >= 'A' && c <= 'F') x |= c - 'A' + 10;
    else return 0;
  }
  j->p += 4;
  *u = x;
  return 1;
}

static int pstr(jp *j, buf *b) {
  j->p++;
  while (j->p < j->end) {
    unsigned char c = *j->p++;
    if (c == '"') return 1;
    if (c < 0x20) return 0;
    if (c != '\\') { bch(b, c); continue; }
    if (j->p >= j->end) return 0;
    switch (c = *j->p++) {
      case '"': case '\\': case '/': bch(b, c); break;
      case 'b': bch(b, '\b'); break;
      case 'f': bch(b, '\f'); break;
      case 'n': bch(b, '\n'); break;
      case 'r': bch(b, '\r'); break;
      case 't': bch(b, '\t'); break;
      case 'u': {
        unsigned u, l;
        if (!hex4(j, &u)) return 0;
        if (u >= 0xD800 && u < 0xDC00 && j->end - j->p >= 6 && j->p[0] == '\\' && j->p[1] == 'u') {
          const char *save = j->p;
          j->p += 2;
          if (hex4(j, &l) && l >= 0xDC00 && l < 0xE000) u = 0x10000 + ((u - 0xD800) << 10) + (l - 0xDC00);
          else j->p = save;
        }
        utf8(b, u);
        break;
      }
      default: return 0;
    }
  }
  return 0;
}

static int isdig(const jp *j) { return j->p < j->end && *j->p >= '0' && *j->p <= '9'; }

static jv *pval(jp *j) {
  ws(j);
  if (j->p >= j->end) return NULL;
  char c = *j->p;
  if (c == '{' || c == '[') {
    if (++j->depth > MAX_DEPTH) return NULL;
    jv *v = jnew(c == '{' ? J_OBJ : J_ARR);
    char close = c == '{' ? '}' : ']';
    j->p++;
    ws(j);
    if (j->p < j->end && *j->p == close) { j->p++; j->depth--; return v; }
    for (;;) {
      char *k = NULL; size_t kl = 0;
      if (v->t == J_OBJ) {
        buf kb = {0};
        ws(j);
        if (j->p >= j->end || *j->p != '"' || !pstr(j, &kb)) { free(kb.p); jfree(v); return NULL; }
        ws(j);
        if (j->p >= j->end || *j->p != ':') { free(kb.p); jfree(v); return NULL; }
        j->p++;
        k = kb.p ? kb.p : strdup(""); kl = kb.n;
      }
      jv *e = pval(j);
      if (!e) { free(k); jfree(v); return NULL; }
      jadd(v, k, kl, e);
      ws(j);
      if (j->p < j->end && *j->p == ',') { j->p++; continue; }
      if (j->p < j->end && *j->p == close) { j->p++; j->depth--; return v; }
      jfree(v);
      return NULL;
    }
  }
  if (c == '"') {
    buf b = {0};
    if (!pstr(j, &b)) { free(b.p); return NULL; }
    jv *v = jnew(J_STR);
    v->s = b.p ? b.p : strdup(""); v->len = b.n;
    return v;
  }
  static const struct { const char *w; int t; } lit[] = {{"true", J_TRUE}, {"false", J_FALSE}, {"null", J_NULL}};
  for (int i = 0; i < 3; i++) {
    size_t l = strlen(lit[i].w);
    if ((size_t)(j->end - j->p) >= l && !memcmp(j->p, lit[i].w, l)) { j->p += l; return jnew(lit[i].t); }
  }
  const char *s = j->p;
  if (*j->p == '-') j->p++;
  if (j->p < j->end && *j->p == '0') j->p++;
  else if (isdig(j)) while (isdig(j)) j->p++;
  else return NULL;
  if (j->p < j->end && *j->p == '.') { j->p++; if (!isdig(j)) return NULL; while (isdig(j)) j->p++; }
  if (j->p < j->end && (*j->p == 'e' || *j->p == 'E')) {
    j->p++;
    if (j->p < j->end && (*j->p == '+' || *j->p == '-')) j->p++;
    if (!isdig(j)) return NULL;
    while (isdig(j)) j->p++;
  }
  char *tmp = strndup(s, j->p - s);
  if (!tmp) abort();
  jv *v = jnew(J_NUM);
  v->num = strtod(tmp, NULL);
  free(tmp);
  return v;
}

static jv *jparse(const char *s, size_t n) {
  buf clean = {0};
  sanitize((const unsigned char *)s, n, &clean);
  jp j = {clean.p ? clean.p : "", (clean.p ? clean.p : "") + clean.n, 0};
  jv *v = pval(&j);
  ws(&j);
  if (v && j.p != j.end) { jfree(v); v = NULL; }
  free(clean.p);
  return v;
}

/* ECMAScript Number::toString: shortest round-trip digits, JS exponent rules. */
static void snum(buf *b, double v) {
  if (!isfinite(v)) { bstr(b, "null"); return; }
  if (v == 0) { bch(b, '0'); return; }
  char t[40], d[20];
  int p = 1;
  for (; p < 17; p++) { snprintf(t, sizeof t, "%.*e", p - 1, v); if (strtod(t, NULL) == v) break; }
  snprintf(t, sizeof t, "%.*e", p - 1, v);
  char *q = t;
  if (*q == '-') { bch(b, '-'); q++; }
  int k = 0;
  for (; *q && *q != 'e'; q++) if (*q != '.') d[k++] = *q;
  while (k > 1 && d[k - 1] == '0') k--;
  d[k] = 0;
  int n = atoi(q + 1) + 1;
  if (k <= n && n <= 21) { bput(b, d, k); for (int i = k; i < n; i++) bch(b, '0'); }
  else if (0 < n && n <= 21) { bput(b, d, n); bch(b, '.'); bput(b, d + n, k - n); }
  else if (-6 < n && n <= 0) { bstr(b, "0."); for (int i = 0; i < -n; i++) bch(b, '0'); bput(b, d, k); }
  else {
    char e[16];
    bch(b, d[0]);
    if (k > 1) { bch(b, '.'); bput(b, d + 1, k - 1); }
    snprintf(e, sizeof e, "e%c%d", n - 1 < 0 ? '-' : '+', abs(n - 1));
    bstr(b, e);
  }
}

static void sstr(buf *b, const char *s, size_t n) {
  char e[8];
  bch(b, '"');
  for (size_t i = 0; i < n; i++) {
    unsigned char c = s[i];
    if (c == '"') bstr(b, "\\\"");
    else if (c == '\\') bstr(b, "\\\\");
    else if (c == '\b') bstr(b, "\\b");
    else if (c == '\f') bstr(b, "\\f");
    else if (c == '\n') bstr(b, "\\n");
    else if (c == '\r') bstr(b, "\\r");
    else if (c == '\t') bstr(b, "\\t");
    else if (c < 0x20) { snprintf(e, sizeof e, "\\u%04x", c); bstr(b, e); }
    else if (c == 0xED && i + 2 < n && (unsigned char)s[i + 1] >= 0xA0) {
      snprintf(e, sizeof e, "\\u%04x", 0xD000 | (s[i + 1] & 0x3F) << 6 | (s[i + 2] & 0x3F));
      bstr(b, e);
      i += 2;
    } else bch(b, c);
  }
  bch(b, '"');
}

/* Array-index keys ("0".."4294967294") come first in JS property order. */
static int keyidx(const char *k, size_t l, unsigned long long *out) {
  if (!l || l > 10 || (l > 1 && k[0] == '0')) return 0;
  unsigned long long v = 0;
  for (size_t i = 0; i < l; i++) { if (k[i] < '0' || k[i] > '9') return 0; v = v * 10 + (k[i] - '0'); }
  *out = v;
  return v < 4294967295ULL;
}

static void nl(buf *b, int ind, int lvl) {
  if (!ind) return;
  bch(b, '\n');
  for (int i = 0; i < ind * lvl; i++) bch(b, ' ');
}

static void ser(buf *b, const jv *v, int ind, int lvl) {
  switch (v->t) {
    case J_NULL: bstr(b, "null"); return;
    case J_TRUE: bstr(b, "true"); return;
    case J_FALSE: bstr(b, "false"); return;
    case J_NUM: snum(b, v->num); return;
    case J_STR: sstr(b, v->s, v->len); return;
  }
  int obj = v->t == J_OBJ;
  if (!v->n) { bstr(b, obj ? "{}" : "[]"); return; }
  size_t *ord = malloc(v->n * sizeof *ord), m = 0;
  if (!ord) abort();
  unsigned long long a, c;
  if (obj) {
    for (size_t i = 0; i < v->n; i++) if (keyidx(v->keys[i], v->klens[i], &a)) ord[m++] = i;
    for (size_t i = 1; i < m; i++)
      for (size_t x = i; x > 0 && (keyidx(v->keys[ord[x - 1]], v->klens[ord[x - 1]], &a),
                                   keyidx(v->keys[ord[x]], v->klens[ord[x]], &c), a > c); x--) {
        size_t t = ord[x]; ord[x] = ord[x - 1]; ord[x - 1] = t;
      }
  }
  for (size_t i = 0; i < v->n; i++) if (!obj || !keyidx(v->keys[i], v->klens[i], &a)) ord[m++] = i;
  bch(b, obj ? '{' : '[');
  for (size_t i = 0; i < v->n; i++) {
    if (i) bch(b, ',');
    nl(b, ind, lvl + 1);
    if (obj) { sstr(b, v->keys[ord[i]], v->klens[ord[i]]); bstr(b, ind ? ": " : ":"); }
    ser(b, v->items[ord[i]], ind, lvl + 1);
  }
  free(ord);
  nl(b, ind, lvl);
  bch(b, obj ? '}' : ']');
}

/* ---------- name validation (String.prototype.trim, UTF-16 length) ---------- */

static unsigned cpat(const unsigned char *s, size_t *i) {
  unsigned c = s[*i];
  if (c < 0x80) { (*i)++; return c; }
  if (c < 0xE0) { c = (c & 0x1F) << 6 | (s[*i + 1] & 0x3F); *i += 2; return c; }
  if (c < 0xF0) { c = (c & 0x0F) << 12 | (s[*i + 1] & 0x3F) << 6 | (s[*i + 2] & 0x3F); *i += 3; return c; }
  c = (c & 0x07) << 18 | (s[*i + 1] & 0x3F) << 12 | (s[*i + 2] & 0x3F) << 6 | (s[*i + 3] & 0x3F);
  *i += 4;
  return c;
}

static int isjsws(unsigned c) {
  return (c >= 9 && c <= 13) || c == 32 || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) ||
         c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000 || c == 0xFEFF;
}

/* Trims s in place (returns new start/len) and its UTF-16 length. */
static size_t trim(const char *s, size_t n, size_t *start, size_t *len) {
  size_t i = 0, a = n, z = 0, units = 0;
  while (i < n) {
    size_t at = i;
    unsigned c = cpat((const unsigned char *)s, &i);
    if (!isjsws(c)) { if (a == n) a = at; z = i; }
  }
  if (a == n) a = z = 0;
  for (i = a; i < z;) units += cpat((const unsigned char *)s, &i) >= 0x10000 ? 2 : 1;
  *start = a; *len = z - a;
  return units;
}

/* ---------- storage ---------- */

static char *data_file, *tmp_file;
static pthread_mutex_t store = PTHREAD_MUTEX_INITIALIZER;

static jv *read_items(void) {
  FILE *f = fopen(data_file, "rb");
  if (!f) { perror(data_file); return NULL; }
  buf b = {0};
  char chunk[8192];
  size_t r;
  while ((r = fread(chunk, 1, sizeof chunk, f)) > 0) bput(&b, chunk, r);
  fclose(f);
  jv *v = jparse(b.p ? b.p : "", b.n);
  free(b.p);
  int ok = v && v->t == J_ARR;
  for (size_t i = 0; ok && i < v->n; i++) {
    jv *id = jget(v->items[i], "id"), *name = jget(v->items[i], "name");
    ok = id && id->t == J_STR && name && name->t == J_STR;
  }
  if (!ok) { fprintf(stderr, "Error: Invalid items data\n"); jfree(v); return NULL; }
  return v;
}

static int write_items(const jv *items) {
  buf b = {0};
  ser(&b, items, 2, 0);
  bch(&b, '\n');
  int fd = open(tmp_file, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644), ok = fd >= 0;
  for (size_t off = 0; ok && off < b.n;) {
    ssize_t w = write(fd, b.p + off, b.n - off);
    if (w < 0 && errno == EINTR) continue;
    ok = w > 0;
    off += ok ? (size_t)w : 0;
  }
  if (fd >= 0 && close(fd)) ok = 0;
  if (ok && rename(tmp_file, data_file)) ok = 0;
  if (!ok) perror(data_file);
  free(b.p);
  return ok;
}

/* ---------- HTTP/1.1 ---------- */

typedef struct { int fd; buf in; size_t off; } conn;

static int fill(conn *c) {
  if (c->off) { memmove(c->in.p, c->in.p + c->off, c->in.n - c->off); c->in.n -= c->off; c->off = 0; }
  char chunk[16384];
  ssize_t r;
  do r = recv(c->fd, chunk, sizeof chunk, 0); while (r < 0 && errno == EINTR);
  if (r <= 0) return 0;
  bput(&c->in, chunk, r);
  return 1;
}
static size_t avail(const conn *c) { return c->in.n - c->off; }
static int need(conn *c, size_t n) { while (avail(c) < n) if (!fill(c)) return 0; return 1; }

static char *findline(conn *c, size_t max) {
  for (;;) {
    char *e = memmem(c->in.p + c->off, avail(c), "\r\n", 2);
    if (e) return e;
    if (avail(c) > max || !fill(c)) return NULL;
  }
}

static int sendall(int fd, const char *p, size_t n) {
  while (n) {
    ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return 0;
    p += w; n -= w;
  }
  return 1;
}

static int respond(conn *c, int status, const char *body, int keep, int head) {
  const char *text = status == 200 ? "OK" : status == 201 ? "Created" : status == 400 ? "Bad Request" :
                     status == 404 ? "Not Found" : status == 413 ? "Payload Too Large" :
                     status == 431 ? "Request Header Fields Too Large" : "Internal Server Error";
  char h[256];
  size_t bl = strlen(body);
  int n = snprintf(h, sizeof h, "HTTP/1.1 %d %s\r\nContent-Type: application/json; charset=utf-8\r\n"
                   "Content-Length: %zu\r\nConnection: %s\r\n\r\n", status, text, bl,
                   keep ? "keep-alive\r\nKeep-Alive: timeout=5" : "close");
  return sendall(c->fd, h, n) && (head || sendall(c->fd, body, bl)) && keep;
}

#define E_JSON "{\"error\":\"Invalid JSON request body\"}"
#define E_500 "{\"error\":\"Internal server error\"}"
#define E_NAME "{\"error\":\"name must be a non-empty string of at most 200 characters\"}"

static int hastoken(const char *v, size_t n, const char *tok) {
  size_t tl = strlen(tok);
  for (size_t i = 0; i < n;) {
    while (i < n && (v[i] == ' ' || v[i] == '\t' || v[i] == ',')) i++;
    size_t s = i;
    while (i < n && v[i] != ',') i++;
    size_t e = i;
    while (e > s && (v[e - 1] == ' ' || v[e - 1] == '\t')) e--;
    if (e - s == tl && !strncasecmp(v + s, tok, tl)) return 1;
  }
  return 0;
}

static int route(const char *p, size_t n, const char *r) {
  size_t rl = strlen(r);
  return (n == rl || (n == rl + 1 && p[rl] == '/')) && !strncasecmp(p, r, rl);
}

static int is_json_type(const char *v, size_t n, int *bad_charset) {
  size_t e = 0;
  while (e < n && v[e] != ';') e++;
  size_t t = e;
  while (t > 0 && (v[t - 1] == ' ' || v[t - 1] == '\t')) t--;
  if (t != 16 || strncasecmp(v, "application/json", 16)) return 0;
  for (size_t i = e; i < n; i++) {
    if (n - i > 8 && !strncasecmp(v + i, "charset=", 8)) {
      const char *cs = v + i + 8;
      size_t cl = n - i - 8;
      if (cl && *cs == '"') { cs++; cl--; }
      *bad_charset = !(cl >= 5 && !strncasecmp(cs, "utf-8", 5) && (cl == 5 || cs[5] == ';' || cs[5] == '"' || cs[5] == ' '));
    }
  }
  return 1;
}

/* Handles one request; returns 1 to keep the connection open. */
static int handle(conn *c) {
  char *eol;
  while (avail(c) < 2 && fill(c)) {}
  while (avail(c) >= 2 && c->in.p[c->off] == '\r' && c->in.p[c->off + 1] == '\n') c->off += 2;
  if (!(eol = findline(c, HEAD_LIMIT))) return avail(c) > HEAD_LIMIT ? respond(c, 431, "", 0, 0) : 0;
  char *rl = c->in.p + c->off, *sp1 = memchr(rl, ' ', eol - rl), *sp2 = sp1 ? memchr(sp1 + 1, ' ', eol - sp1 - 1) : NULL;
  if (!sp1 || !sp2 || sp1 == rl || sp2 == sp1 + 1 || eol - sp2 - 1 != 8 || strncmp(sp2 + 1, "HTTP/1.", 7) ||
      (sp2[8] != '0' && sp2[8] != '1')) return respond(c, 400, "", 0, 0);
  int http11 = sp2[8] == '1';
  char method[16] = {0}, path[2048];
  size_t ml = sp1 - rl, pl = 0;
  if (ml >= sizeof method) return respond(c, 400, "", 0, 0);
  memcpy(method, rl, ml);
  for (char *q = sp1 + 1; q < sp2 && *q != '?' && pl < sizeof path - 1; q++) path[pl++] = *q;
  path[pl] = 0;
  size_t lineoff = eol + 2 - c->in.p;

  long long clen = -1;
  int chunked = 0, has_te = 0, json = 0, bad_cs = 0, keep = http11, bad_enc = 0;
  for (;;) {
    c->off = lineoff;
    if (!(eol = findline(c, HEAD_LIMIT))) return avail(c) > HEAD_LIMIT ? respond(c, 431, "", 0, 0) : 0;
    char *h = c->in.p + c->off;
    lineoff = eol + 2 - c->in.p;
    if (eol == h) break;
    if (*h == ' ' || *h == '\t') return respond(c, 400, "", 0, 0);
    char *colon = memchr(h, ':', eol - h);
    if (!colon || colon == h || colon[-1] == ' ' || colon[-1] == '\t') return respond(c, 400, "", 0, 0);
    size_t nl_ = colon - h;
    char *v = colon + 1, *ve = eol;
    while (v < ve && (*v == ' ' || *v == '\t')) v++;
    while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) ve--;
    size_t vl = ve - v;
    if (nl_ == 14 && !strncasecmp(h, "content-length", 14)) {
      long long x = 0;
      if (!vl || vl > 15) return respond(c, 400, "", 0, 0);
      for (size_t i = 0; i < vl; i++) { if (v[i] < '0' || v[i] > '9') return respond(c, 400, "", 0, 0); x = x * 10 + (v[i] - '0'); }
      if (clen >= 0 && clen != x) return respond(c, 400, "", 0, 0);
      clen = x;
    } else if (nl_ == 17 && !strncasecmp(h, "transfer-encoding", 17)) {
      has_te = 1;
      size_t e = vl;
      while (e > 0 && v[e - 1] != ',') e--;
      const char *last = v + e;
      while (last < ve && (*last == ' ' || *last == '\t')) last++;
      chunked = ve - last == 7 && !strncasecmp(last, "chunked", 7);
      if (!chunked) return respond(c, 400, "", 0, 0);
    } else if (nl_ == 12 && !strncasecmp(h, "content-type", 12)) {
      json = is_json_type(v, vl, &bad_cs);
    } else if (nl_ == 16 && !strncasecmp(h, "content-encoding", 16)) {
      bad_enc = !(vl == 8 && !strncasecmp(v, "identity", 8));
    } else if (nl_ == 10 && !strncasecmp(h, "connection", 10)) {
      if (hastoken(v, vl, "close")) keep = 0;
      else if (hastoken(v, vl, "keep-alive")) keep = 1;
    }
  }
  if (has_te && clen >= 0) return respond(c, 400, "", 0, 0);
  c->off = lineoff;

  /* Body: express.json() parses JSON bodies on every route, capped at 10kb. */
  int has_body = has_te || clen >= 0, limit = json ? BODY_LIMIT : DISCARD_LIMIT, over = 0;
  buf body = {0};
  if (chunked) {
    for (;;) {
      if (!(eol = findline(c, 1024))) { free(body.p); return 0; }
      unsigned long long sz = 0;
      char *q = c->in.p + c->off;
      int digits = 0;
      for (; q < eol && strchr("0123456789abcdefABCDEF", *q) && *q; q++, digits++)
        sz = sz * 16 + (*q <= '9' ? *q - '0' : (*q | 32) - 'a' + 10);
      if (!digits || digits > 8) { free(body.p); return respond(c, 400, "", 0, 0); }
      c->off = eol + 2 - c->in.p;
      if (!sz) {
        for (;;) {
          if (!(eol = findline(c, HEAD_LIMIT))) { free(body.p); return 0; }
          int empty = eol == c->in.p + c->off;
          c->off = eol + 2 - c->in.p;
          if (empty) break;
        }
        break;
      }
      if (body.n + sz > (size_t)limit) { over = 1; keep = 0; break; }
      if (!need(c, sz + 2)) { free(body.p); return 0; }
      bput(&body, c->in.p + c->off, sz);
      c->off += sz + 2;
    }
  } else if (clen > 0) {
    if (clen > limit) { over = 1; keep = 0; }
    else {
      if (!need(c, clen)) return 0;
      bput(&body, c->in.p + c->off, clen);
      c->off += clen;
    }
  }

  int head = !strcmp(method, "HEAD"), get = head || !strcmp(method, "GET"), status = 200, ret;
  const char *out = NULL;
  buf res = {0};
  jv *req = NULL;
  if (json && has_body) {
    const char *p = body.p ? body.p : "";
    size_t n = body.n;
    if (bad_cs || bad_enc) { fprintf(stderr, "Error: unsupported %s\n", bad_cs ? "charset" : "content encoding"); status = 500; out = E_500; }
    else if (over) { status = 413; out = E_JSON; }
    else {
      if (n >= 3 && !memcmp(p, "\xEF\xBB\xBF", 3)) p += 3, n -= 3;
      size_t i = 0;
      while (i < n && (p[i] == ' ' || p[i] == '\t' || p[i] == '\n' || p[i] == '\r')) i++;
      if (!n) req = jnew(J_OBJ);
      else if (i == n || (p[i] != '{' && p[i] != '[') || !(req = jparse(p, n))) { status = 400; out = E_JSON; }
    }
  }
  free(body.p);

  if (out) {}
  else if (get && route(path, pl, "/health")) out = "{\"status\":\"ok\",\"message\":\"Hello from the unoptimized starter!\"}";
  else if (get && route(path, pl, "/items")) {
    pthread_mutex_lock(&store);
    jv *items = read_items();
    pthread_mutex_unlock(&store);
    if (items) { ser(&res, items, 0, 0); out = res.p; jfree(items); }
    else { status = 500; out = E_500; }
  } else if (!strcmp(method, "POST") && route(path, pl, "/items")) {
    jv *name = req ? jget(req, "name") : NULL;
    size_t s, l;
    size_t units = name && name->t == J_STR ? trim(name->s, name->len, &s, &l) : 0;
    if (!units || units > 200) { status = 400; out = E_NAME; }
    else {
      unsigned char r[16];
      char id[37];
      for (size_t got = 0; got < sizeof r;) { ssize_t g = getrandom(r + got, sizeof r - got, 0); if (g > 0) got += g; else if (errno != EINTR) abort(); }
      r[6] = (r[6] & 0x0F) | 0x40;
      r[8] = (r[8] & 0x3F) | 0x80;
      snprintf(id, sizeof id, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
               r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
      jv *item = jnew(J_OBJ), *idv = jnew(J_STR), *nv = jnew(J_STR);
      idv->s = strdup(id); idv->len = 36;
      if (!(nv->s = malloc(l + 1))) abort();
      memcpy(nv->s, name->s + s, l); nv->s[l] = 0; nv->len = l;
      jadd(item, strdup("id"), 2, idv);
      jadd(item, strdup("name"), 4, nv);
      pthread_mutex_lock(&store);
      jv *items = read_items();
      int ok = 0;
      if (items) { jadd(items, NULL, 0, item); ok = write_items(items); jfree(items); }
      pthread_mutex_unlock(&store);
      if (ok) { status = 201; out = ""; }
      else { status = 500; out = E_500; if (!items) jfree(item); }
      if (ok) {
        /* item was freed with items; rebuild the response from id + trimmed name */
        bstr(&res, "{\"id\":\""); bstr(&res, id); bstr(&res, "\",\"name\":");
        sstr(&res, name->s + s, l); bch(&res, '}');
        out = res.p;
      }
    }
  } else { status = 404; out = "{\"error\":\"Not found\"}"; }

  ret = respond(c, status, out, keep, head);
  free(res.p);
  jfree(req);
  return ret;
}

static void *serve(void *arg) {
  conn c = {(int)(long)arg, {0}, 0};
  struct timeval tv = {5, 0};
  int one = 1;
  setsockopt(c.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  setsockopt(c.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
  setsockopt(c.fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  while (handle(&c)) {}
  close(c.fd);
  free(c.in.p);
  return NULL;
}

static void on_signal(int sig) { (void)sig; _exit(0); }

static void mkdirs(char *p) {
  for (char *s = p + 1; *s; s++)
    if (*s == '/') { *s = 0; mkdir(p, 0755); *s = '/'; }
  mkdir(p, 0755);
}

int main(void) {
  signal(SIGPIPE, SIG_IGN);
  signal(SIGTERM, on_signal);
  signal(SIGINT, on_signal);

  char cwd[4096], *dir;
  const char *env = getenv("DATA_DIR");
  if (env && *env) dir = strdup(env);
  else if (getcwd(cwd, sizeof cwd - 5)) { dir = malloc(strlen(cwd) + 6); sprintf(dir, "%s/data", cwd); }
  else { perror("getcwd"); return 1; }
  size_t dl = strlen(dir);
  while (dl > 1 && dir[dl - 1] == '/') dir[--dl] = 0;
  mkdirs(dir);
  data_file = malloc(dl + 16); tmp_file = malloc(dl + 20);
  sprintf(data_file, "%s/items.json", dl == 1 && *dir == '/' ? "" : dir);
  sprintf(tmp_file, "%s.tmp", data_file);
  if (access(data_file, F_OK)) {
    FILE *f = fopen(data_file, "wx");
    if (!f || fputs("[]\n", f) < 0 || fclose(f)) { perror(data_file); return 1; }
  }

  const char *ps = getenv("PORT");
  int port = ps && *ps ? atoi(ps) : 3000, one = 1;
  int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_ANY)};
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) || listen(s, 511)) { perror("listen"); return 1; }
  printf("Workshop API listening on port %d; data: %s\n", port, data_file);
  fflush(stdout);

  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  pthread_attr_setstacksize(&attr, 512 * 1024);
  for (;;) {
    int fd = accept4(s, NULL, NULL, SOCK_CLOEXEC);
    if (fd < 0) continue;
    pthread_t t;
    if (pthread_create(&t, &attr, serve, (void *)(long)fd)) close(fd);
  }
}
