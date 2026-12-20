/* A development build's window into the TV (built only with SB_TPK_NETLOG; never in a published package: the
   package check fails on the marker below). Developer Mode gives no shell on a retail Samsung, so the app itself
   answers on the home network, port 8079:
     GET /log            the kept log (applog.log), its last 512 KB
     GET /log?from=N     the kept log from byte N (X-Size: its size now; a log that rotated starts again at 0)
     GET /key?k=Right&n=3&gap=150   presses a remote key n times (the Tizen key names of host_bridge.c)
     GET /shot           a PNG of the app's own layer (the film is on the TV's video plane, not in it)
     GET /stats          frame figures since the last reset, and how long ago the viewer last pressed a key
     GET /stats?reset=1  the figures started again (a measured run)
     GET /prof?on=1      the drawing thread's sampling profiler on from the next start (on=0: off)
     GET /seek?t=1500&pf=1   one scrub press landing at 1500 s, committed 1.2 s later as a viewer's; pf=0 turns the
                         cache's fetch ahead of seeks off (pf=1 on again) for a comparison
   One request at a time, on its own thread at normal priority; nothing runs while nobody asks. */
#ifdef SB_TPK_NETLOG
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <stdint.h>
#include <SDL2/SDL.h>
#include "ui/gl.h"
#include "stb_image_write.h"

#define DEVNET_PORT 8079
static const char marker[] = "SB_TPK_NETLOG development build: log server on port 8079";

extern void sb_host_key(const char *name, int down);
volatile int tpk_dev_seek_ms, tpk_dev_prefetch_off; /* (/seek: taken by the player's frame) */
extern int tpk_dev_screen_w(void), tpk_dev_screen_h(void);

/* ---- the screenshot: asked by the server thread, read on the app's thread at its next present ---- */
static pthread_mutex_t shMu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t shCv = PTHREAD_COND_INITIALIZER;
static int shWant, shDone, shW, shH; static unsigned char *shPx;
void tpk_devnet_frame(void) {
  pthread_mutex_lock(&shMu); int want = shWant; pthread_mutex_unlock(&shMu);
  if (!want) return;
  int w = tpk_dev_screen_w(), h = tpk_dev_screen_h(); unsigned char *px = w > 0 && h > 0 ? malloc((size_t)w * h * 4) : NULL, *out = NULL;
  int ow = w / 2, oh = h / 2;
  if (px) { glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px); out = malloc((size_t)ow * oh * 3);
    if (out) for (int y = 0; y < oh; y++) for (int x = 0; x < ow; x++) { const unsigned char *s = px + ((size_t)(h - 1 - y * 2) * w + (size_t)x * 2) * 4; unsigned char *d = out + ((size_t)y * ow + x) * 3; d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; } }
  free(px);
  pthread_mutex_lock(&shMu); shWant = 0; shDone = 1; shPx = out; shW = ow; shH = oh; pthread_cond_broadcast(&shCv); pthread_mutex_unlock(&shMu);
}

static int send_all(int fd, const void *p, size_t n) { const char *c = p; while (n) { ssize_t w = send(fd, c, n, MSG_NOSIGNAL); if (w < 0 && errno == EINTR) continue; if (w <= 0) return 0; c += w; n -= (size_t)w; } return 1; }
static void reply(int fd, int code, const char *type, const void *body, size_t n, long long size) {
  char h[256]; int k = snprintf(h, sizeof h, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %u\r\nX-Size: %lld\r\nConnection: close\r\n\r\n", code, code == 200 ? "OK" : "Error", type, (unsigned)n, size);
  if (send_all(fd, h, (size_t)k) && n) send_all(fd, body, n); }
static const char *arg(const char *q, const char *name, char *out, size_t cap) {
  out[0] = 0; size_t l = strlen(name);
  for (const char *p = q; p && *p; ) { if (!strncmp(p, name, l) && p[l] == '=') { p += l + 1; size_t i = 0; while (*p && *p != '&' && *p != ' ' && i + 1 < cap) out[i++] = *p++; out[i] = 0; return out; } p = strchr(p, '&'); if (p) p++; }
  return NULL; }

typedef struct { unsigned char *b; size_t n, cap; } Buf;
static void png_put(void *ctx, void *data, int size) { Buf *b = ctx; if (size <= 0) return; if (b->n + (size_t)size > b->cap) { size_t c = (b->n + (size_t)size) * 2; unsigned char *nb = realloc(b->b, c); if (!nb) return; b->b = nb; b->cap = c; } memcpy(b->b + b->n, data, (size_t)size); b->n += (size_t)size; }

static void serve(int fd) {
  char req[2048]; size_t got = 0;
  while (got < sizeof req - 1) { ssize_t r = recv(fd, req + got, sizeof req - 1 - got, 0); if (r <= 0) break; got += (size_t)r; req[got] = 0; if (strstr(req, "\r\n\r\n")) break; }
  req[got] = 0;
  if (strncmp(req, "GET /", 5)) { reply(fd, 400, "text/plain", "GET only\n", 9, 0); return; }
  const char *path = req + 4, *q = strchr(path, '?'); const char *sp = strchr(path, ' '); if (q && sp && q > sp) q = NULL;
  char v[96];
  if (!strncmp(path, "/log", 4) && (path[4] == ' ' || path[4] == '?')) {
    const char *dd = getenv("SB_DATA_DIR"); char fp[1100]; snprintf(fp, sizeof fp, "%s/applog.log", dd ? dd : ".");
    FILE *f = fopen(fp, "rb"); if (!f) { reply(fd, 404, "text/plain", "no log\n", 7, 0); return; }
    fseek(f, 0, SEEK_END); long long size = ftell(f); if (size < 0) size = 0;
    long long from = q && arg(q + 1, "from", v, sizeof v) ? atoll(v) : size - 512 * 1024;
    if (from < 0) from = 0; if (from > size) from = 0; /* (rotated since: from its start) */
    size_t n = (size_t)(size - from); char *b = malloc(n + 1); size_t g = 0;
    if (b) { fseek(f, (long)from, SEEK_SET); g = fread(b, 1, n, f); }
    fclose(f); reply(fd, 200, "text/plain; charset=utf-8", b ? b : "", g, size); free(b); return; }
  if (!strncmp(path, "/key", 4)) {
    char k[64]; if (!q || !arg(q + 1, "k", k, sizeof k) || !k[0]) { reply(fd, 400, "text/plain", "k=\n", 3, 0); return; }
    int n = arg(q + 1, "n", v, sizeof v) ? atoi(v) : 1, gap = arg(q + 1, "gap", v, sizeof v) ? atoi(v) : 150;
    if (n < 1) n = 1; if (n > 50) n = 50; if (gap < 0) gap = 0; if (gap > 5000) gap = 5000;
    fprintf(stderr, "[devnet] key %s x%d (gap %d ms)\n", k, n, gap);
    extern volatile int tpk_dev_injecting;
    for (int i = 0; i < n; i++) { tpk_dev_injecting = 1; sb_host_key(k, 1); usleep(40000); sb_host_key(k, 0); tpk_dev_injecting = 0; if (i + 1 < n) usleep((useconds_t)gap * 1000); }
    reply(fd, 200, "text/plain", "ok\n", 3, 0); return; }
  if (!strncmp(path, "/shot", 5)) {
    pthread_mutex_lock(&shMu); shDone = 0; shWant = 1;
    struct timeval tv; gettimeofday(&tv, NULL); struct timespec ts = { tv.tv_sec + 3, tv.tv_usec * 1000 };
    while (!shDone) if (pthread_cond_timedwait(&shCv, &shMu, &ts) == ETIMEDOUT) break;
    unsigned char *px = shDone ? shPx : NULL; int w = shW, h = shH; shPx = NULL; shWant = 0; pthread_mutex_unlock(&shMu);
    if (!px) { reply(fd, 503, "text/plain", "no frame drawn\n", 15, 0); return; }
    Buf b = { 0 }; stbi_write_png_to_func(png_put, &b, w, h, 3, px, w * 3); free(px);
    reply(fd, b.n ? 200 : 500, "image/png", b.b, b.n, 0); free(b.b); return; }
  if (!strncmp(path, "/stats", 6)) {
    extern void dev_stats_reset(void); extern int dev_stats_text(char *, size_t);
    if (q && arg(q + 1, "reset", v, sizeof v) && atoi(v)) { dev_stats_reset(); fprintf(stderr, "[devnet] frame figures started again\n"); }
    char *b = malloc(8192); if (!b) { reply(fd, 500, "text/plain", "", 0, 0); return; }
    int n = dev_stats_text(b, 8192); reply(fd, 200, "text/plain; charset=utf-8", b, n > 0 ? (size_t)n : 0, 0); free(b); return; }
  if (!strncmp(path, "/prof", 5)) { /* the drawing thread's samples in frames over 30 ms ([prof] lines), from the next start on, until /prof?on=0 */
    extern const char *plat_data_dir(void); char p[1200]; snprintf(p, sizeof p, "%s/devprof", plat_data_dir()); int on = q && arg(q + 1, "on", v, sizeof v) && atoi(v);
    if (on) { FILE *f = fopen(p, "w"); if (f) fclose(f); } else remove(p); fprintf(stderr, "[devnet] the profiler %s from the next start\n", on ? "on" : "off");
    reply(fd, 200, "text/plain", on ? "on\n" : "off\n", on ? 3 : 4, 0); return; }
  if (!strncmp(path, "/seek", 5)) {
    if (q && arg(q + 1, "pf", v, sizeof v)) tpk_dev_prefetch_off = !atoi(v);
    double t = q && arg(q + 1, "t", v, sizeof v) ? atof(v) : -1;
    if (t > 0 && t < 1e6) tpk_dev_seek_ms = (int)(t * 1000);
    fprintf(stderr, "[devnet] seek to %.0f s, fetching ahead of seeks %s\n", t, tpk_dev_prefetch_off ? "off" : "on");
    reply(fd, 200, "text/plain", "ok\n", 3, 0); return; }
  reply(fd, 404, "text/plain", "/log /key /shot /stats /prof /seek\n", 35, 0);
}

static void *accept_loop(void *arg) {
  int ls = (int)(intptr_t)arg;
  for (;;) { int fd = accept(ls, NULL, NULL); if (fd < 0) { if (errno != EINTR) usleep(100000); continue; }
    struct timeval to = { 10, 0 }; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &to, sizeof to); setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &to, sizeof to);
    serve(fd); shutdown(fd, SHUT_WR); close(fd); }
  return NULL; }

void tpk_devnet_start(void) {
  static int started; if (started) return; started = 1;
  int ls = socket(AF_INET, SOCK_STREAM, 0); if (ls < 0) { fprintf(stderr, "[devnet] no socket: %s\n", strerror(errno)); return; }
  int one = 1; setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  struct sockaddr_in a; memset(&a, 0, sizeof a); a.sin_family = AF_INET; a.sin_port = htons(DEVNET_PORT); a.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(ls, (struct sockaddr *)&a, sizeof a) || listen(ls, 4)) { fprintf(stderr, "[devnet] port %d: %s\n", DEVNET_PORT, strerror(errno)); close(ls); return; }
  pthread_t t; if (pthread_create(&t, NULL, accept_loop, (void *)(intptr_t)ls) == 0) pthread_detach(t);
  fprintf(stderr, "[devnet] %s\n", marker);
}
#else
typedef int devnet_unused; /* (a published build: nothing here) */
#endif
