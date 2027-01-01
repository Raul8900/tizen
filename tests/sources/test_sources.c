/* Tests for dedicated source-search queue, ~1 s cancellation across all states,
   wait/addon timing logs, streams sheet leave-vs-close behavior, and removed update checks. */
#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#undef assert
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define assert(x) CHECK(x)

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <io.h>
typedef SOCKET sock_t;
#define BAD_SOCK INVALID_SOCKET
#define sock_close closesocket
#define dup_fd _dup
#define dup2_fd _dup2
#define fileno_fd _fileno
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int sock_t;
#define BAD_SOCK (-1)
#define sock_close close
#define dup_fd dup
#define dup2_fd dup2
#define fileno_fd fileno
#endif

#include <curl/curl.h>
#include "cJSON.h"
#include "core/app.h"
#include "core/best.h"
#include "core/hit.h"
#include "core/i18n.h"
#include "core/keys.h"
#include "core/net.h"
#include "core/stremio.h"
#include "core/update.h"
#include "platform/plat.h"
#include "screens/livehub.h"
#include "screens/player.h"
#include "screens/settings.h"
#include "screens/streams.h"
#include "ui/gfx.h"
#include "ui/glass.h"
#include "ui/icon.h"
#include "ui/sound.h"
#include "ui/text.h"
#include "ui/widgets.h"

/* ---- monotonic clock & SDL ticks ----------------------------------------------------------- */
static double fakeNow = 100.0;
static double mono_s(void) {
#ifdef _WIN32
  static LARGE_INTEGER freq;
  LARGE_INTEGER cnt;
  if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&cnt);
  return (double)cnt.QuadPart / (double)freq.QuadPart;
#else
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec + ts.tv_nsec * 1e-9;
#endif
}
static void msleep(int ms) {
#ifdef _WIN32
  Sleep((DWORD)ms);
#else
  struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
  nanosleep(&ts, NULL);
#endif
}
uint32_t SDL_GetTicks(void) { return (uint32_t)(mono_s() * 1000.0); }

/* ---- minimal app/UI/platform/store stubs --------------------------------------------------- */
TopNav topNav;
Scr SCR = SCR_DETAIL;
Screen *app_overlay;
int app_splash_done = 1;
static int g_idle = 10, g_playerOpen, g_lunaPumps;
static char g_dataDir[512], g_assetDir[512];
static cJSON *g_store;
static int g_updVerRemoved;

double app_now(void) { return fakeNow; }
int app_rtl(void) { return 0; }
int app_ok_down(void) { return 0; }
float app_hold_k(double t0) { (void)t0; return 0; }
void app_go(Scr s, const void *params, int noStack) { (void)s; (void)params; (void)noStack; }
void app_play(const Stream *s, const char *t, const char *id, const char *vid, int fromStart) {
  (void)s; (void)t; (void)id; (void)vid; (void)fromStart;
}
void app_occluder(float x, float y, float w, float h) { (void)x; (void)y; (void)w; (void)h; }
void app_occluder_drop(void) {}
void app_refresh_boards(void) {}
void detail_refresh_watched(void) {}
void sound_focus(void) {}
float app_idle(void) { return (float)g_idle; }
int player_open(void) { return g_playerOpen; }
void player_zap_begin(void) {}
void player_quiet_next(void) {}
void player_next_alt_stream(const Stream *orig) { (void)orig; }
void hub_close(void) {}
void settings_open_about(void) {}
void plat_luna_pump(void) { g_lunaPumps++; }
void plat_thread_background(int prio) { (void)prio; }
const char *plat_device_name(void) { return "Tizen Test"; }
const char *plat_data_dir(void) { return g_dataDir; }
const char *plat_asset_dir(void) { return g_assetDir; }
int sbh_newer(void) { return 0; }

const char *store_get(const char *k, const char *def) {
  cJSON *v = g_store ? cJSON_GetObjectItemCaseSensitive(g_store, k) : NULL;
  return cJSON_IsString(v) && v->valuestring ? v->valuestring : def;
}
void store_set(const char *k, const char *v) {
  if (!g_store) g_store = cJSON_CreateObject();
  cJSON_DeleteItemFromObjectCaseSensitive(g_store, k);
  cJSON_AddStringToObject(g_store, k, v ? v : "");
}
void store_remove(const char *k) {
  if (k && !strcmp(k, "updVer")) g_updVerRemoved++;
  if (g_store) cJSON_DeleteItemFromObjectCaseSensitive(g_store, k);
}
cJSON *store_node(const char *k) { return g_store ? cJSON_GetObjectItemCaseSensitive(g_store, k) : NULL; }
void store_set_node(const char *k, cJSON *v) {
  if (!g_store) g_store = cJSON_CreateObject();
  if (store_node(k) == v) return;
  cJSON_DeleteItemFromObjectCaseSensitive(g_store, k);
  cJSON_AddItemToObject(g_store, k, v);
}
cJSON *store_root_node(const char *k) { return store_node(k); }
void store_root_set_node(const char *k, cJSON *v) { store_set_node(k, v); }
void store_save(void) {}
void store_flush(void) {}
int store_person_on(void) { return 0; }
const char *store_data_dir(void) { return g_dataDir; }
int store_bool(const char *k, int def) { (void)k; return def; }
double store_num(const char *k, double def) { (void)k; return def; }
const char *profiles_active(void) { return "a"; }
const char *profiles_id(void) { return "a"; }
unsigned profiles_gen(void) { return 1; }
void profiles_account_enter(void) {}
void profiles_account_leave(void) {}
void profiles_on_switch(void (*fn)(void)) { (void)fn; }
void profsync_init(void) {}
int profsync_dirty(void) { return 0; }
void profsync_changed(void) {}
void profcarry_keep(void) {}
void profcarry_fetch(void) {}
void profcarry_lib_changed(void) {}
int profcarry_ours(const char *k) { (void)k; return 0; }
void profcarry_seen(const char *k) { (void)k; }
void notify_post(const char *t, int kind) { (void)t; (void)kind; }
void notify_cw_hidden(void) {}
void notify_new(void) {}
void notify_refresh(void) {}
int cache_file(const char *k, char *out, size_t cap) { (void)k; (void)out; (void)cap; return 0; }
unsigned char *cache_read(const char *k, int maxAge, size_t *len) { (void)k; (void)maxAge; if (len) *len = 0; return NULL; }
void cache_write(const char *k, const void *b, size_t n) { (void)k; (void)b; (void)n; }
void scrobble_mark(const char *t, const char *id, const char *vid, int w) { (void)t; (void)id; (void)vid; (void)w; }
void scrobble_reload(void) {}
int scrobble_state(void) { return 0; }
void scrobble_unlink(void) {}
void traktrows_dirty(void) {}
int traktrows_defs(void *out, int max) { (void)out; (void)max; return 0; }
void traktrows_fetch(void) {}
void traktrows_forget(void) {}
int traktrows_is(const char *id) { (void)id; return 0; }
void traktwatch_push(const char *t, const char *id, const char *vid, int w) { (void)t; (void)id; (void)vid; (void)w; }
int tw_ep(void) { return 0; }
void tw_forget(void) {}
void tw_mark_eps(void) {}
void tw_mark_movie(void) {}
int tw_movie(void) { return 0; }
int tw_on(void) { return 0; }
int tw_play_of(void) { return 0; }
int tw_plays(void) { return 0; }
void tw_reload(void) {}
int tw_show_known(void) { return 0; }
unsigned tw_ver(void) { return 0; }
int forcedsubs_entry(const cJSON *e, const char *lbl) { (void)e; (void)lbl; return 0; }
int progress_now_ms(char *out, size_t cap) { snprintf(out, cap, "2026-01-01T00:00:00.000Z"); return 1; }
int progress_exists(const char *p) { (void)p; return 0; }
int progress_path(const char *dir, const char *id, char *out, size_t cap) { (void)dir; (void)id; if (cap) out[0] = 0; return 0; }
void progress_reset_cache(void) {}
void progress_reconcile_file(void) {}
void progress_remove_file(void) {}
void progress_save_file(void) {}
int progress_load(const char *uid, const char *pid, cJSON **out, double *ms) { (void)uid; (void)pid; (void)out; (void)ms; return 0; }
int progress_save(const char *uid, const char *pid, const char *id, const char *vid, double t, double d, int w, int mk, double ms) {
  (void)uid; (void)pid; (void)id; (void)vid; (void)t; (void)d; (void)w; (void)mk; (void)ms; return 0;
}
void progress_remove(const char *uid, const char *pid, const char *id) { (void)uid; (void)pid; (void)id; }
int vcache_mark_offset(const char *id, double t, double d, uint64_t off) { (void)id; (void)t; (void)d; (void)off; return 0; }
int vcache_has_saved(const Stream *st, const char *id, const char *vid) { (void)st; (void)id; (void)vid; return 0; }
void vcache_clear(void) {}
int vc_eligible(const char *u) { (void)u; return 0; }
int vcr_check_url(const char *u) { (void)u; return 1; }
const char *T(const char *s) { return s; }
const char *T1(const char *s, const char *k, const char *v) { (void)k; (void)v; return s; }
const char *T2(const char *s, const char *k1, const char *v1, const char *k2, const char *v2) { (void)k1; (void)v1; (void)k2; (void)v2; return s; }
const char *i18n_tr(const char *s) { return s; }
const char *i18n_tr1(const char *s, const char *k, const char *v) { (void)k; (void)v; return s; }
unsigned i18n_gen(void) { return 1; }

/* graphics/UI no-ops needed to link streams.c and update.c */
void nudge_start(Nudge *n, int k) { (void)n; (void)k; }
void nudge_tick(Nudge *n, float dt) { (void)n; (void)dt; }
float nudge_x(const Nudge *n) { (void)n; return 0; }
float nudge_y(const Nudge *n) { (void)n; return 0; }
void sglass_bake(SGlass *g, float x, float y, float w, float h) { (void)g; (void)x; (void)y; (void)w; (void)h; g->ok = 1; }
void sglass_tick(SGlass *g, float dt) { (void)g; (void)dt; }
void sglass_draw(const SGlass *g, float x, float y, float w, float h, float r) { (void)g; (void)x; (void)y; (void)w; (void)h; (void)r; }
void lglass_accent(float x, float y, float w, float h, float r, float a) { (void)x; (void)y; (void)w; (void)h; (void)r; (void)a; }
void gfx_rect(float x, float y, float w, float h, uint32_t c) { (void)x; (void)y; (void)w; (void)h; (void)c; }
void gfx_rrect(float x, float y, float w, float h, float r, uint32_t c) { (void)x; (void)y; (void)w; (void)h; (void)r; (void)c; }
void gfx_rrect_v(float x, float y, float w, float h, float r, uint32_t t, uint32_t b) { (void)x; (void)y; (void)w; (void)h; (void)r; (void)t; (void)b; }
void gfx_ring(float x, float y, float w, float h, float r, float lw, uint32_t c) { (void)x; (void)y; (void)w; (void)h; (void)r; (void)lw; (void)c; }
void gfx_ring_out(float x, float y, float w, float h, float r, float lw, uint32_t c) { (void)x; (void)y; (void)w; (void)h; (void)r; (void)lw; (void)c; }
void gfx_circle(float cx, float cy, float r, uint32_t c) { (void)cx; (void)cy; (void)r; (void)c; }
void gfx_shadow(float x, float y, float w, float h, float r, float b, uint32_t c) { (void)x; (void)y; (void)w; (void)h; (void)r; (void)b; (void)c; }
void gfx_shadow_under(float x, float y, float w, float h, float r, float b, uint32_t c, float ux, float uy, float uw, float uh, float ur) {
  (void)x; (void)y; (void)w; (void)h; (void)r; (void)b; (void)c; (void)ux; (void)uy; (void)uw; (void)uh; (void)ur;
}
void gfx_clip_push(float x, float y, float w, float h) { (void)x; (void)y; (void)w; (void)h; }
void gfx_clip_pop(void) {}
void gfx_opacity_push(float a) { (void)a; }
void gfx_opacity_pop(void) {}
void gfx_offset_push(float x, float y) { (void)x; (void)y; }
void gfx_offset_pop(void) {}
void gfx_scale_push(float sx, float sy, float ox, float oy) { (void)sx; (void)sy; (void)ox; (void)oy; }
void gfx_scale_pop(void) {}
float text_width(const char *s, int px, int wt, float tr) { (void)px; (void)wt; (void)tr; return s ? (float)strlen(s) * 10.0f : 0; }
int text_line_height(int px) { return px + 6; }
float text_draw(const char *s, float x, float y, int px, int wt, uint32_t c, float tr, float mw, int al) {
  (void)s; (void)x; (void)y; (void)px; (void)wt; (void)c; (void)tr; (void)mw; (void)al; return 0;
}
int text_draw_wrapped(const char *s, float x, float y, float mw, int ml, int px, int wt, uint32_t c, float tr, int al, float lh) {
  (void)s; (void)x; (void)y; (void)mw; (void)ml; (void)px; (void)wt; (void)c; (void)tr; (void)al; (void)lh; return 1;
}
int text_wrap_count(const char *s, float mw, int ml, int px, int wt, float tr) {
  (void)s; (void)mw; (void)ml; (void)px; (void)wt; (void)tr; return 1;
}
void text_upper(char *s, size_t cap) { (void)s; (void)cap; }
void icon_draw(const char *n, float x, float y, float sz, uint32_t c) { (void)n; (void)x; (void)y; (void)sz; (void)c; }
void ph_text(float x, float y, float w, int n, int px, float lh, int al) { (void)x; (void)y; (void)w; (void)n; (void)px; (void)lh; (void)al; }
float key_hint(float x, float y, int k, const char *lbl, uint32_t c, int left) { (void)x; (void)y; (void)k; (void)lbl; (void)c; (void)left; return 0; }
void hold_trace_draw(float x, float y, float w, float h, float r, float k) { (void)x; (void)y; (void)w; (void)h; (void)r; (void)k; }
void hit_add(float x, float y, float w, float h, HitFn f, HitFn a, int v, int b) { (void)x; (void)y; (void)w; (void)h; (void)f; (void)a; (void)v; (void)b; }
void hit_act(float x, float y, float w, float h, HitFn a, int v, int b) { (void)x; (void)y; (void)w; (void)h; (void)a; (void)v; (void)b; }
void hit_shield(float x, float y, float w, float h) { (void)x; (void)y; (void)w; (void)h; }
void sound_play(int s) { (void)s; }
int best_on(void) { return 0; }
int best_dur(const cJSON *m, const char *t) { (void)m; (void)t; return 0; }
const Stream *best_pick(const Stream *const *l, int n, double dur, const TvCaps *c, double mbps, BestRate *r) {
  (void)l; (void)n; (void)dur; (void)c; (void)mbps; if (r) memset(r, 0, sizeof *r); return NULL;
}
int best_rate(const Stream *s, const TvCaps *c, double mbps, double dur, BestRate *r) {
  (void)s; (void)c; (void)mbps; (void)dur; if (r) memset(r, 0, sizeof *r); return 0;
}
void sheet_back(void) {}
uint32_t acc_a(float a) { (void)a; return 0xffffffffu; }
uint32_t ACC, ACC2, ACC3, ACC_FG;

/* Override sb_addons in test? stremio.c defines sb_addons(), reading store_node("addons"). */

/* ---- loopback TCP test server -------------------------------------------------------------- */
static pthread_mutex_t srvMu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t srvCv = PTHREAD_COND_INITIALIZER;
static sock_t srvSock = BAD_SOCK;
static int srvPort;
static int srvStop;
static int slowInSrv, silentAccepted, partialSent, fastServed;
static int releaseSlow, releaseAddonB, releasePartial, addonBHits, addonAHits, holdAddonA;
static int totalHttpHits;
static int releaseFinishGate, finishGateHits;
static char g_url[256];

static int send_all(sock_t fd, const char *buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    int n = send(fd, buf + off, (int)(len - off), 0);
    if (n <= 0) return -1;
    off += (size_t)n;
  }
  return 0;
}

static void reply_json(sock_t fd, int code, const char *body) {
  char hdr[512];
  int hl = snprintf(hdr, sizeof hdr,
      "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
      code, code == 200 ? "OK" : "ERR", strlen(body));
  if (send_all(fd, hdr, (size_t)hl) == 0) (void)send_all(fd, body, strlen(body));
}

typedef struct { sock_t fd; } Conn;
static void *conn_thread(void *arg) {
  Conn *cn = arg;
  sock_t fd = cn->fd;
  free(cn);

  char req[2048];
  int n = 0;
  struct timeval tv = { 5, 0 };
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof tv);
  while (n < (int)sizeof req - 1) {
    int r = recv(fd, req + n, (int)sizeof req - 1 - n, 0);
    if (r <= 0) break;
    n += r;
    req[n] = 0;
    if (strstr(req, "\r\n\r\n")) break;
  }
  char path[512] = "/";
  if (n > 0) sscanf(req, "GET %511s ", path);

  pthread_mutex_lock(&srvMu);
  totalHttpHits++;
  pthread_mutex_unlock(&srvMu);

  if (strstr(path, "/slow_hang")) {
    pthread_mutex_lock(&srvMu);
    slowInSrv++;
    pthread_cond_broadcast(&srvCv);
    while (!releaseSlow && !srvStop) pthread_cond_wait(&srvCv, &srvMu);
    pthread_mutex_unlock(&srvMu);
    reply_json(fd, 200, "{\"ok\":true}");
  } else if (strstr(path, "/silent")) {
    pthread_mutex_lock(&srvMu);
    silentAccepted++;
    pthread_cond_broadcast(&srvCv);
    while (!srvStop) {
      /* Wait until client closes or srvStop */
      pthread_mutex_unlock(&srvMu);
      char tmp[16];
      fd_set rf; FD_ZERO(&rf); FD_SET(fd, &rf);
      struct timeval stv = { 0, 50000 };
      int sr = select((int)fd + 1, &rf, NULL, NULL, &stv);
      if (sr > 0) {
        int rr = recv(fd, tmp, sizeof tmp, 0);
        if (rr <= 0) { sock_close(fd); return NULL; }
      }
      pthread_mutex_lock(&srvMu);
    }
    pthread_mutex_unlock(&srvMu);
  } else if (strstr(path, "/partial")) {
    const char *p1 = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n{\"streams\":[";
    (void)send_all(fd, p1, strlen(p1));
    pthread_mutex_lock(&srvMu);
    partialSent++;
    pthread_cond_broadcast(&srvCv);
    while (!releasePartial && !srvStop) pthread_cond_wait(&srvCv, &srvMu);
    pthread_mutex_unlock(&srvMu);
    const char *p2 = "{\"name\":\"P\",\"url\":\"http://127.0.0.1:1/p.mkv\"}]}";
    (void)send_all(fd, p2, strlen(p2));
  } else if (strstr(path, "/fast_src")) {
    pthread_mutex_lock(&srvMu);
    fastServed++;
    pthread_cond_broadcast(&srvCv);
    pthread_mutex_unlock(&srvMu);
    reply_json(fd, 200, "{\"streams\":[{\"name\":\"SRC\",\"url\":\"http://127.0.0.1:1/src.mkv\"}]}");
  } else if (strstr(path, "/addon_a/")) {
    pthread_mutex_lock(&srvMu);
    addonAHits++;
    pthread_cond_broadcast(&srvCv);
    while (holdAddonA && !releaseFinishGate && !srvStop) pthread_cond_wait(&srvCv, &srvMu);
    pthread_mutex_unlock(&srvMu);
    reply_json(fd, 200, "{\"streams\":[{\"name\":\"A1\",\"url\":\"http://127.0.0.1:1/a1.mkv\"}]}");
  } else if (strstr(path, "/addon_b/")) {
    pthread_mutex_lock(&srvMu);
    addonBHits++;
    pthread_cond_broadcast(&srvCv);
    while (!releaseAddonB && !srvStop) pthread_cond_wait(&srvCv, &srvMu);
    pthread_mutex_unlock(&srvMu);
    reply_json(fd, 200, "{\"streams\":[{\"name\":\"B1\",\"url\":\"http://127.0.0.1:1/b1.mkv\"}]}");
  } else if (strstr(path, "/finish_gate/")) {
    pthread_mutex_lock(&srvMu);
    finishGateHits++;
    pthread_cond_broadcast(&srvCv);
    while (!releaseFinishGate && !srvStop) pthread_cond_wait(&srvCv, &srvMu);
    pthread_mutex_unlock(&srvMu);
    reply_json(fd, 200, "{\"streams\":[{\"name\":\"F1\",\"url\":\"http://127.0.0.1:1/f1.mkv\"}]}");
  } else if (strstr(path, "/bad_json/")) {
    reply_json(fd, 200, "not-valid-json");
  } else if (strstr(path, "/no_answer/")) {
    /* Drop connection immediately without HTTP headers -> status 0 ("no answer") */
  } else {
    reply_json(fd, 404, "{\"err\":\"nope\"}");
  }
  sock_close(fd);
  return NULL;
}

static void *accept_thread(void *arg) {
  (void)arg;
  for (;;) {
    struct sockaddr_in ca; socklen_t cl = sizeof ca;
    sock_t c = accept(srvSock, (struct sockaddr *)&ca, &cl);
    if (c == BAD_SOCK) {
      pthread_mutex_lock(&srvMu);
      int stop = srvStop;
      pthread_mutex_unlock(&srvMu);
      if (stop) break;
      continue;
    }
    Conn *cn = malloc(sizeof *cn);
    cn->fd = c;
    pthread_t t;
    pthread_create(&t, NULL, conn_thread, cn);
    pthread_detach(t);
  }
  return NULL;
}

static void srv_start(void) {
#ifdef _WIN32
  WSADATA wsa;
  assert(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#endif
  srvSock = socket(AF_INET, SOCK_STREAM, 0);
  assert(srvSock != BAD_SOCK);
  int one = 1;
  setsockopt(srvSock, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
  struct sockaddr_in addr; memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  assert(bind(srvSock, (struct sockaddr *)&addr, sizeof addr) == 0);
  assert(listen(srvSock, 64) == 0);
  socklen_t al = sizeof addr;
  assert(getsockname(srvSock, (struct sockaddr *)&addr, &al) == 0);
  srvPort = ntohs(addr.sin_port);
  pthread_t t;
  pthread_create(&t, NULL, accept_thread, NULL);
  pthread_detach(t);
}

static void srv_stop_all(void) {
  pthread_mutex_lock(&srvMu);
  srvStop = 1;
  pthread_cond_broadcast(&srvCv);
  pthread_mutex_unlock(&srvMu);
  if (srvSock != BAD_SOCK) { sock_close(srvSock); srvSock = BAD_SOCK; }
}

static void wait_until_cond(int *val, int target, int timeoutMs) {
  double end = mono_s() + timeoutMs / 1000.0;
  while (mono_s() < end) {
    pthread_mutex_lock(&srvMu);
    int v = *val;
    pthread_mutex_unlock(&srvMu);
    if (v >= target) return;
    net_pump();
    msleep(10);
  }
  pthread_mutex_lock(&srvMu);
  int v = *val;
  pthread_mutex_unlock(&srvMu);
  fprintf(stderr, "WAIT TIMEOUT: got %d want >= %d\n", v, target);
  assert(0);
}

static void wait_pending(int want, int timeoutMs) {
  double end = mono_s() + timeoutMs / 1000.0;
  while (mono_s() < end) {
    net_pump();
    if (net_pending() == want) return;
    msleep(10);
  }
  fprintf(stderr, "PENDING TIMEOUT: got %d want %d\n", net_pending(), want);
  assert(0);
}

/* ---- mock libcurl for Windows (matches libcurl progress callback cadence) ------------------ */
#ifdef USE_MOCK_CURL
typedef size_t (*WriteCb)(char *, size_t, size_t, void *);
typedef int (*XferCb)(void *, curl_off_t, curl_off_t, curl_off_t, curl_off_t);
typedef struct {
  char url[1024];
  WriteCb wfn, hfn;
  void *wud, *hud;
  XferCb xfn;
  void *xud;
  int noprogress;
  long timeoutMs, connectTimeoutMs, responseCode;
} FakeCurl;

static int slistLive;
static void *mock_easy_init(void) { return calloc(1, sizeof(FakeCurl)); }
static void mock_easy_cleanup(void *h) { free(h); }
static void mock_easy_reset(void *h) { memset(h, 0, sizeof(FakeCurl)); ((FakeCurl *)h)->noprogress = 1; }
static struct curl_slist *mock_slist_append(struct curl_slist *l, const char *s) {
  struct curl_slist *n = calloc(1, sizeof *n);
  n->data = strdup(s);
  __atomic_add_fetch(&slistLive, 1, __ATOMIC_RELAXED);
  if (!l) return n;
  struct curl_slist *t = l;
  while (t->next) t = t->next;
  t->next = n;
  return l;
}
static void mock_slist_free_all(struct curl_slist *l) {
  while (l) {
    struct curl_slist *n = l->next;
    free(l->data);
    free(l);
    __atomic_sub_fetch(&slistLive, 1, __ATOMIC_RELAXED);
    l = n;
  }
}
static CURLcode mock_global_init(long f) { (void)f; return CURLE_OK; }
static CURLcode mock_easy_setopt(CURL *hh, CURLoption opt, ...) {
  FakeCurl *c = hh;
  va_list ap;
  va_start(ap, opt);
  switch (opt) {
    case CURLOPT_URL: snprintf(c->url, sizeof c->url, "%s", va_arg(ap, const char *)); break;
    case CURLOPT_WRITEFUNCTION: c->wfn = va_arg(ap, WriteCb); break;
    case CURLOPT_WRITEDATA: c->wud = va_arg(ap, void *); break;
    case CURLOPT_HEADERFUNCTION: c->hfn = va_arg(ap, WriteCb); break;
    case CURLOPT_HEADERDATA: c->hud = va_arg(ap, void *); break;
    case CURLOPT_XFERINFOFUNCTION: c->xfn = va_arg(ap, XferCb); break;
    case CURLOPT_XFERINFODATA: c->xud = va_arg(ap, void *); break;
    case CURLOPT_NOPROGRESS: c->noprogress = (int)va_arg(ap, long); break;
    case CURLOPT_TIMEOUT_MS: c->timeoutMs = va_arg(ap, long); break;
    case CURLOPT_CONNECTTIMEOUT_MS: c->connectTimeoutMs = va_arg(ap, long); break;
    case CURLOPT_HTTPHEADER:
    case CURLOPT_RESOLVE:
    case CURLOPT_POSTFIELDS:
    case CURLOPT_USERAGENT:
    case CURLOPT_ACCEPT_ENCODING:
    case CURLOPT_CAINFO:
    case CURLOPT_CUSTOMREQUEST:
    case CURLOPT_SHARE: (void)va_arg(ap, void *); break;
    default: (void)va_arg(ap, long); break;
  }
  va_end(ap);
  return CURLE_OK;
}
static CURLcode mock_easy_getinfo(CURL *hh, CURLINFO info, ...) {
  FakeCurl *c = hh;
  va_list ap;
  va_start(ap, info);
  if (info == CURLINFO_RESPONSE_CODE) *va_arg(ap, long *) = c->responseCode;
  else if (info == CURLINFO_NUM_CONNECTS) *va_arg(ap, long *) = 1;
  va_end(ap);
  return CURLE_OK;
}
static CURLcode mock_easy_perform(CURL *hh) {
  FakeCurl *c = hh;
  c->responseCode = 0;
  /* Parse http://127.0.0.1:<port><path> */
  char host[64] = "", path[512] = "/";
  int port = 0;
  if (sscanf(c->url, "http://%63[^:/]:%d%511s", host, &port, path) < 2) return CURLE_COULDNT_CONNECT;
  if (!c->noprogress && c->xfn && c->xfn(c->xud, 0, 0, 0, 0)) return CURLE_ABORTED_BY_CALLBACK;

  sock_t fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd == BAD_SOCK) return CURLE_COULDNT_CONNECT;
  struct sockaddr_in sa; memset(&sa, 0, sizeof sa);
  sa.sin_family = AF_INET;
  sa.sin_port = htons((uint16_t)port);
  sa.sin_addr.s_addr = inet_addr(host);
  if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) { sock_close(fd); return CURLE_COULDNT_CONNECT; }

  char req[1024];
  int rl = snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n\r\n", path, host, port);
  if (send_all(fd, req, (size_t)rl) != 0) { sock_close(fd); return CURLE_COULDNT_CONNECT; }

  double t0 = mono_s(), lastPoll = t0;
  double deadline = t0 + (c->timeoutMs > 0 ? c->timeoutMs : 20000) / 1000.0;
  int hdrDone = 0;
  char buf[4096];
  size_t accLen = 0;
  char hdrBuf[4096];

  for (;;) {
    double now = mono_s();
    if (now >= deadline) { sock_close(fd); return CURLE_OPERATION_TIMEDOUT; }
    /* Real libcurl invokes XFERINFOFUNCTION roughly once per second while waiting. */
    if (!c->noprogress && c->xfn && now - lastPoll >= 0.9) {
      lastPoll = now;
      if (c->xfn(c->xud, 0, 0, 0, 0)) { sock_close(fd); return CURLE_ABORTED_BY_CALLBACK; }
    }
    fd_set rf; FD_ZERO(&rf); FD_SET(fd, &rf);
    struct timeval tv = { 0, 50000 };
    int sr = select((int)fd + 1, &rf, NULL, NULL, &tv);
    if (sr < 0) { sock_close(fd); return CURLE_COULDNT_CONNECT; }
    if (sr == 0) continue;
    int r = recv(fd, buf, sizeof buf, 0);
    if (r <= 0) { sock_close(fd); return CURLE_OK; }
    if (!hdrDone) {
      size_t room = sizeof hdrBuf - 1 - accLen;
      size_t cp = (size_t)r < room ? (size_t)r : room;
      memcpy(hdrBuf + accLen, buf, cp);
      accLen += cp;
      hdrBuf[accLen] = 0;
      char *sep = strstr(hdrBuf, "\r\n\r\n");
      if (sep) {
        hdrDone = 1;
        *sep = 0;
        const char *sp = strchr(hdrBuf, ' ');
        c->responseCode = sp ? atoi(sp + 1) : 0;
        size_t hdrBytes = (size_t)(sep - hdrBuf) + 4;
        size_t bodyStart = (size_t)r - (accLen - hdrBytes);
        if (bodyStart < (size_t)r && c->wfn) {
          size_t bl = (size_t)r - bodyStart;
          if (c->wfn(buf + bodyStart, 1, bl, c->wud) != bl) { sock_close(fd); return CURLE_ABORTED_BY_CALLBACK; }
        }
      }
    } else if (c->wfn) {
      if (c->wfn(buf, 1, (size_t)r, c->wud) != (size_t)r) { sock_close(fd); return CURLE_ABORTED_BY_CALLBACK; }
    }
  }
}

void *dlopen(const char *name, int flags) { (void)flags; return name && strstr(name, "curl") ? (void *)0x1 : NULL; }
const char *dlerror(void) { return "mock"; }
void *dlsym(void *h, const char *sym) {
  if (h != (void *)0x1 || !sym) return NULL;
  if (!strcmp(sym, "curl_easy_init")) return (void *)mock_easy_init;
  if (!strcmp(sym, "curl_easy_setopt")) return (void *)mock_easy_setopt;
  if (!strcmp(sym, "curl_easy_perform")) return (void *)mock_easy_perform;
  if (!strcmp(sym, "curl_easy_getinfo")) return (void *)mock_easy_getinfo;
  if (!strcmp(sym, "curl_easy_cleanup")) return (void *)mock_easy_cleanup;
  if (!strcmp(sym, "curl_easy_reset")) return (void *)mock_easy_reset;
  if (!strcmp(sym, "curl_slist_append")) return (void *)mock_slist_append;
  if (!strcmp(sym, "curl_slist_free_all")) return (void *)mock_slist_free_all;
  if (!strcmp(sym, "curl_global_init")) return (void *)mock_global_init;
  return NULL;
}
#endif

/* ---- stderr capture helper ----------------------------------------------------------------- */
static int savedErrFd = -1;
static char errPath[512];
static void cap_err_start(void) {
  fflush(stderr);
  snprintf(errPath, sizeof errPath, "%s/stderr_cap.log", g_dataDir);
  FILE *f = fopen(errPath, "wb");
  assert(f);
  savedErrFd = dup_fd(fileno_fd(stderr));
  assert(savedErrFd >= 0);
  assert(dup2_fd(fileno_fd(f), fileno_fd(stderr)) >= 0);
  fclose(f);
}
static char *cap_err_stop(void) {
  fflush(stderr);
  assert(savedErrFd >= 0);
  assert(dup2_fd(savedErrFd, fileno_fd(stderr)) >= 0);
#ifdef _WIN32
  _close(savedErrFd);
#else
  close(savedErrFd);
#endif
  savedErrFd = -1;
  FILE *f = fopen(errPath, "rb");
  assert(f);
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  char *buf = calloc((size_t)sz + 1, 1);
  if (sz > 0) (void)fread(buf, 1, (size_t)sz, f);
  fclose(f);
  return buf;
}

/* ---- helper: set addons list --------------------------------------------------------------- */
static void set_addons_json(const char *json) {
  cJSON *a = cJSON_Parse(json);
  assert(a);
  store_set_node("addons", a);
}

/* ---- Test 1: all 6 slow workers stuck -> source request starts immediately ---------------- */
typedef struct { int calls, lastSt; unsigned waited, run; } NetRec;
static void rec_cb(int st, const unsigned char *b, size_t n, void *ud) {
  (void)b; (void)n;
  NetRec *r = ud;
  r->calls++;
  r->lastSt = st;
  net_cur_timing(&r->waited, &r->run);
}

static void test_source_isolation(void) {
  char slowUrl[128], srcUrl[128];
  snprintf(slowUrl, sizeof slowUrl, "http://127.0.0.1:%d/slow_hang", srvPort);
  snprintf(srcUrl, sizeof srcUrl, "http://127.0.0.1:%d/fast_src", srvPort);

  pthread_mutex_lock(&srvMu);
  slowInSrv = 0; releaseSlow = 0; fastServed = 0;
  pthread_mutex_unlock(&srvMu);

  NetRec slowRec[7]; memset(slowRec, 0, sizeof slowRec);
  unsigned slowIds[7];
  for (int i = 0; i < 6; i++) slowIds[i] = net_get_timeout(slowUrl, 60000, rec_cb, &slowRec[i]);
  wait_until_cond(&slowInSrv, 6, 3000);
  for (int i = 0; i < 6; i++) assert(net_running_ms(slowIds[i]) >= 0);

  /* A 7th slow request MUST stay queued while all 6 slow workers are occupied. */
  slowIds[6] = net_get_timeout(slowUrl, 60000, rec_cb, &slowRec[6]);
  msleep(100);
  assert(net_running_ms(slowIds[6]) == -1);

  /* Source request MUST bypass the saturated slow queue immediately. */
  NetRec srcRec; memset(&srcRec, 0, sizeof srcRec);
  double t0 = mono_s();
  unsigned srcId = net_get_source(srcUrl, 60000, rec_cb, &srcRec);
  while (!srcRec.calls && mono_s() - t0 < 2.0) { net_pump(); msleep(5); }
  assert(srcRec.calls == 1 && srcRec.lastSt == 200);
  assert(srcRec.waited < 250);
  assert(srcId != 0 && fastServed == 1);
  assert(net_running_ms(slowIds[6]) == -1);

  pthread_mutex_lock(&srvMu);
  releaseSlow = 1;
  pthread_cond_broadcast(&srvCv);
  pthread_mutex_unlock(&srvMu);
  wait_pending(0, 5000);
  for (int i = 0; i < 7; i++) assert(slowRec[i].calls == 1 && slowRec[i].lastSt == 200);
  printf("PASS test_source_isolation (src waited=%u ms, run=%u ms)\n", srcRec.waited, srcRec.run);
}

/* ---- Test 2: cancelling a silent server frees worker in ~1 s ------------------------------- */
static void test_silent_cancel_frees_worker(void) {
  char silUrl[128], fastUrl[128];
  snprintf(silUrl, sizeof silUrl, "http://127.0.0.1:%d/silent", srvPort);
  snprintf(fastUrl, sizeof fastUrl, "http://127.0.0.1:%d/fast_src", srvPort);

  pthread_mutex_lock(&srvMu);
  silentAccepted = 0; fastServed = 0;
  pthread_mutex_unlock(&srvMu);

  NetRec silRec[6]; memset(silRec, 0, sizeof silRec);
  unsigned ids[6];
  for (int i = 0; i < 6; i++) ids[i] = net_get_source(silUrl, 60000, rec_cb, &silRec[i]);
  wait_until_cond(&silentAccepted, 6, 3000);

  /* 7th source request sits queued because all 6 source workers are busy on /silent. */
  NetRec fastRec; memset(&fastRec, 0, sizeof fastRec);
  unsigned fid = net_get_source(fastUrl, 60000, rec_cb, &fastRec);
  msleep(80);
  assert(net_running_ms(fid) == -1 && !fastRec.calls);

  double t0 = mono_s();
  net_cancel(ids[0]);
  while (!fastRec.calls && mono_s() - t0 < 2.5) { net_pump(); msleep(10); }
  double dt = mono_s() - t0;
  assert(fastRec.calls == 1 && fastRec.lastSt == 200);
  assert(silRec[0].calls == 1 && silRec[0].lastSt == -1);
  assert(dt < 2.2);

  for (int i = 1; i < 6; i++) net_cancel(ids[i]);
  wait_pending(0, 3000);
  for (int i = 1; i < 6; i++) assert(silRec[i].calls == 1 && silRec[i].lastSt == -1);
  printf("PASS test_silent_cancel_frees_worker (freed in %.2f s)\n", dt);
}

/* ---- Test 3: cancel while queued, connecting, receiving, finished, delivering ------------- */
typedef struct {
  int parts, ans, done, cancelInPart;
  unsigned tok;
} StRec;
static void st_part(StreamGroup *g, int gi, void *ud) {
  (void)gi;
  StRec *r = ud;
  r->parts++;
  free(g->items);
  if (r->cancelInPart && r->tok) {
    unsigned t = r->tok;
    r->tok = 0;
    sb_streams_cancel(t);
  }
}
static void st_ans(int pending, int count, void *ud) { (void)pending; (void)count; ((StRec *)ud)->ans++; }
static void st_done(int total, void *ud) { (void)total; ((StRec *)ud)->done++; }

static void test_cancel_all_states_and_logs(void) {
  char addons[2048];
  cap_err_start();

  /* 3a: Queued cancel */
  char silUrl[128];
  snprintf(silUrl, sizeof silUrl, "http://127.0.0.1:%d/silent", srvPort);
  NetRec blockers[6]; memset(blockers, 0, sizeof blockers);
  unsigned bids[6];
  pthread_mutex_lock(&srvMu); silentAccepted = 0; pthread_mutex_unlock(&srvMu);
  for (int i = 0; i < 6; i++) bids[i] = net_get_source(silUrl, 60000, rec_cb, &blockers[i]);
  wait_until_cond(&silentAccepted, 6, 3000);

  snprintf(addons, sizeof addons,
      "[{\"transportUrl\":\"http://127.0.0.1:%d/fast_src/manifest.json\",\"manifest\":{\"id\":\"qa\",\"name\":\"QueuedAddon\",\"resources\":[\"stream\"],\"types\":[\"movie\"]}}]",
      srvPort);
  set_addons_json(addons);
  StRec qRec; memset(&qRec, 0, sizeof qRec);
  unsigned qTok = sb_streams_ex("movie", "tt1", SB_SQ_SOURCE, st_part, st_done, st_ans, &qRec);
  assert(qRec.ans == 1); /* initial ans from streams_req */
  qRec.ans = 0;
  sb_streams_cancel(qTok);
  for (int i = 0; i < 6; i++) net_cancel(bids[i]);
  wait_pending(0, 3000);
  assert(qRec.parts == 0 && qRec.ans == 0 && qRec.done == 0);

  /* 3b: Connecting/waiting-for-first-byte cancel */
  snprintf(addons, sizeof addons,
      "[{\"transportUrl\":\"http://127.0.0.1:%d/silent/manifest.json\",\"manifest\":{\"id\":\"sa\",\"name\":\"SilentAddon\",\"resources\":[\"stream\"],\"types\":[\"movie\"]}}]",
      srvPort);
  set_addons_json(addons);
  pthread_mutex_lock(&srvMu); silentAccepted = 0; pthread_mutex_unlock(&srvMu);
  StRec cRec; memset(&cRec, 0, sizeof cRec);
  unsigned cTok = sb_streams_ex("movie", "tt2", SB_SQ_SOURCE, st_part, st_done, st_ans, &cRec);
  cRec.ans = 0;
  wait_until_cond(&silentAccepted, 1, 3000);
  sb_streams_cancel(cTok);
  wait_pending(0, 3000);
  assert(cRec.parts == 0 && cRec.ans == 0 && cRec.done == 0);

  /* 3c: Receiving mid-body cancel */
  snprintf(addons, sizeof addons,
      "[{\"transportUrl\":\"http://127.0.0.1:%d/partial/manifest.json\",\"manifest\":{\"id\":\"pa\",\"name\":\"PartialAddon\",\"resources\":[\"stream\"],\"types\":[\"movie\"]}}]",
      srvPort);
  set_addons_json(addons);
  pthread_mutex_lock(&srvMu); partialSent = 0; releasePartial = 0; pthread_mutex_unlock(&srvMu);
  StRec rRec; memset(&rRec, 0, sizeof rRec);
  unsigned rTok = sb_streams_ex("movie", "tt3", SB_SQ_SOURCE, st_part, st_done, st_ans, &rRec);
  rRec.ans = 0;
  wait_until_cond(&partialSent, 1, 3000);
  sb_streams_cancel(rTok);
  pthread_mutex_lock(&srvMu); releasePartial = 1; pthread_cond_broadcast(&srvCv); pthread_mutex_unlock(&srvMu);
  wait_pending(0, 3000);
  assert(rRec.parts == 0 && rRec.ans == 0 && rRec.done == 0);

  /* 3d: Just finished (sitting in finished queue before net_pump) */
  snprintf(addons, sizeof addons,
      "[{\"transportUrl\":\"http://127.0.0.1:%d/finish_gate/manifest.json\",\"manifest\":{\"id\":\"fa\",\"name\":\"FinAddon\",\"resources\":[\"stream\"],\"types\":[\"movie\"]}}]",
      srvPort);
  set_addons_json(addons);
  pthread_mutex_lock(&srvMu); finishGateHits = 0; releaseFinishGate = 0; pthread_mutex_unlock(&srvMu);
  StRec fRec; memset(&fRec, 0, sizeof fRec);
  unsigned fTok = sb_streams_ex("movie", "tt4", SB_SQ_SOURCE, st_part, st_done, st_ans, &fRec);
  fRec.ans = 0;
  wait_until_cond(&finishGateHits, 1, 3000);
  pthread_mutex_lock(&srvMu); releaseFinishGate = 1; pthread_cond_broadcast(&srvCv); pthread_mutex_unlock(&srvMu);
  msleep(120); /* let worker push into finished WITHOUT calling net_pump() */
  sb_streams_cancel(fTok);
  wait_pending(0, 3000);
  assert(fRec.parts == 0 && fRec.ans == 0 && fRec.done == 0);

  /* 3e: Cancel inside delivering (first addon's part callback cancels the second already in delivering) */
  snprintf(addons, sizeof addons,
      "[{\"transportUrl\":\"http://127.0.0.1:%d/addon_a/manifest.json\",\"manifest\":{\"id\":\"da\",\"name\":\"DelivA\",\"resources\":[\"stream\"],\"types\":[\"movie\"]}},"
      " {\"transportUrl\":\"http://127.0.0.1:%d/addon_b/manifest.json\",\"manifest\":{\"id\":\"db\",\"name\":\"DelivB\",\"resources\":[\"stream\"],\"types\":[\"movie\"]}}]",
      srvPort, srvPort);
  set_addons_json(addons);
  pthread_mutex_lock(&srvMu);
  addonAHits = 0; addonBHits = 0; holdAddonA = 0; releaseAddonB = 1;
  pthread_mutex_unlock(&srvMu);
  StRec dRec; memset(&dRec, 0, sizeof dRec);
  dRec.cancelInPart = 1;
  dRec.tok = sb_streams_ex("movie", "tt5", SB_SQ_SOURCE, st_part, st_done, st_ans, &dRec);
  dRec.ans = 0;
  msleep(150); /* both finish into finished list before pump */
  wait_pending(0, 3000);
  assert(dRec.parts == 1 && dRec.ans == 0 && dRec.done == 0);

  /* Normal completed search and 3 failure modes log timing format cleanly without URLs or tokens */
  snprintf(addons, sizeof addons,
      "[{\"transportUrl\":\"http://127.0.0.1:%d/fast_src/manifest.json?token=SECRET123\",\"manifest\":{\"id\":\"ok\",\"name\":\"FastAddon\",\"resources\":[\"stream\"],\"types\":[\"movie\"]}},"
      " {\"transportUrl\":\"http://127.0.0.1:%d/err404/manifest.json?token=SECRET456\",\"manifest\":{\"id\":\"e404\",\"name\":\"ErrAddon\",\"resources\":[\"stream\"],\"types\":[\"movie\"]}},"
      " {\"transportUrl\":\"http://127.0.0.1:%d/bad_json/manifest.json\",\"manifest\":{\"id\":\"bj\",\"name\":\"BadJsonAddon\",\"resources\":[\"stream\"],\"types\":[\"movie\"]}},"
      " {\"transportUrl\":\"http://127.0.0.1:%d/no_answer/manifest.json\",\"manifest\":{\"id\":\"na\",\"name\":\"NoAnsAddon\",\"resources\":[\"stream\"],\"types\":[\"movie\"]}}]",
      srvPort, srvPort, srvPort, srvPort);
  set_addons_json(addons);
  StRec okRec; memset(&okRec, 0, sizeof okRec);
  sb_streams_ex("movie", "tt6", SB_SQ_SOURCE, st_part, st_done, st_ans, &okRec);
  wait_pending(0, 3000);
  assert(okRec.parts == 1 && okRec.done == 1);

  char *logs = cap_err_stop();
  assert(!strstr(logs, "QueuedAddon"));
  assert(!strstr(logs, "SilentAddon"));
  assert(!strstr(logs, "PartialAddon"));
  assert(!strstr(logs, "FinAddon"));
  /* In 3e, whichever addon ran first cancelled the second already in delivering. */
  assert((strstr(logs, "DelivA") != NULL) != (strstr(logs, "DelivB") != NULL));
  assert(!strstr(logs, "SECRET123"));
  assert(!strstr(logs, "SECRET456"));
  assert(!strstr(logs, "127.0.0.1"));
  assert(strstr(logs, "[addon] streams from FastAddon: 1 (waited "));
  assert(strstr(logs, "[addon] streams from ErrAddon: HTTP error 404 (waited "));
  assert(strstr(logs, "[addon] streams from BadJsonAddon: not JSON (waited "));
  assert(strstr(logs, "[addon] streams from NoAnsAddon: no answer (waited "));
  assert(strstr(logs, ", addon "));
  free(logs);
#ifdef USE_MOCK_CURL
  assert(__atomic_load_n(&slistLive, __ATOMIC_RELAXED) == 0);
#endif
  printf("PASS test_cancel_all_states_and_logs\n");
}

/* ---- Test 4 & 5: streams sheet leave-and-return vs close-and-reopen ----------------------- */
static void test_streams_leave_and_reopen(void) {
  char addons[2048];
  snprintf(addons, sizeof addons,
      "[{\"transportUrl\":\"http://127.0.0.1:%d/addon_a/manifest.json\",\"manifest\":{\"id\":\"a\",\"name\":\"AddonA\",\"resources\":[\"stream\"],\"types\":[\"movie\"]}},"
      " {\"transportUrl\":\"http://127.0.0.1:%d/addon_b/manifest.json\",\"manifest\":{\"id\":\"b\",\"name\":\"AddonB\",\"resources\":[\"stream\"],\"types\":[\"movie\"]}}]",
      srvPort, srvPort);
  set_addons_json(addons);

  /* Test 4: Leave a title mid-search and return -> fresh, complete search */
  pthread_mutex_lock(&srvMu);
  addonAHits = 0; addonBHits = 0; holdAddonA = 0; releaseAddonB = 0;
  pthread_mutex_unlock(&srvMu);

  streams_show("movie", "tt111", "tt111", "Movie 111", NULL);
  wait_until_cond(&addonAHits, 1, 3000);
  wait_until_cond(&addonBHits, 1, 3000);
  msleep(80);
  net_pump();

  /* Different title id or over-player must NOT cancel this sheet. */
  streams_cancel_for("movie", "tt999");
  msleep(40);
  assert(net_pending() >= 1);

  /* Leave title (what detail.c::leave() does). */
  streams_close(1);
  streams_cancel_for("movie", "tt111");
  wait_pending(0, 3000);

  /* Return to the same title: must start a fresh, complete search (hits go 1 -> 2). */
  pthread_mutex_lock(&srvMu); releaseAddonB = 1; pthread_cond_broadcast(&srvCv); pthread_mutex_unlock(&srvMu);
  streams_show("movie", "tt111", "tt111", "Movie 111", NULL);
  wait_until_cond(&addonAHits, 2, 3000);
  wait_until_cond(&addonBHits, 2, 3000);
  wait_pending(0, 3000);
  streams_close(1);
  streams_cancel_for("movie", "tt111");

  /* Test 5: Close and reopen sheet on the same title -> search continues and results are kept */
  pthread_mutex_lock(&srvMu);
  addonAHits = 0; addonBHits = 0; holdAddonA = 0; releaseAddonB = 0;
  pthread_mutex_unlock(&srvMu);

  streams_show("movie", "tt222", "tt222", "Movie 222", NULL);
  wait_until_cond(&addonAHits, 1, 3000);
  wait_until_cond(&addonBHits, 1, 3000);
  msleep(60);
  net_pump();

  /* Close sheet while staying on title (must NOT cancel). */
  streams_close(0);
  assert(!streams_open());
  pthread_mutex_lock(&srvMu); releaseAddonB = 1; pthread_cond_broadcast(&srvCv); pthread_mutex_unlock(&srvMu);
  wait_pending(0, 3000);

  /* Reopen on the same title: MUST reuse results without issuing new HTTP hits. */
  streams_show("movie", "tt222", "tt222", "Movie 222", NULL);
  msleep(80);
  net_pump();
  pthread_mutex_lock(&srvMu);
  int ah = addonAHits, bh = addonBHits;
  pthread_mutex_unlock(&srvMu);
  assert(ah == 1 && bh == 1);
  assert(net_pending() == 0);
  streams_close(1);

  /* Over-player sheet must NOT be cancelled by streams_cancel_for(); a later Detail open resets overP. */
  pthread_mutex_lock(&srvMu);
  addonAHits = 0; addonBHits = 0; holdAddonA = 0; releaseAddonB = 0;
  pthread_mutex_unlock(&srvMu);
  streams_show_over_player("movie", "tt333", "Channel 333");
  wait_until_cond(&addonBHits, 1, 3000);
  streams_cancel_for("movie", "tt333");
  msleep(40);
  assert(net_pending() >= 1);
  streams_close(1);
  pthread_mutex_lock(&srvMu); releaseAddonB = 1; pthread_cond_broadcast(&srvCv); pthread_mutex_unlock(&srvMu);
  wait_pending(0, 3000);

  pthread_mutex_lock(&srvMu);
  addonAHits = 0; addonBHits = 0; holdAddonA = 0; releaseAddonB = 0;
  pthread_mutex_unlock(&srvMu);
  streams_show("movie", "tt444", "tt444", "Movie 444", NULL);
  wait_until_cond(&addonBHits, 1, 3000);
  streams_cancel_for("movie", "tt444");
  wait_pending(0, 3000);
  streams_close(1);
  printf("PASS test_streams_leave_and_reopen\n");
}

/* ---- Test 6: no update HTTP request at startup or later; luna pump & USB notices kept ----- */
static int g_noticeFired;
static void on_usb_notice(void) { g_noticeFired++; }

static void test_no_update_check(void) {
  pthread_mutex_lock(&srvMu);
  int hitsBefore = totalHttpHits;
  pthread_mutex_unlock(&srvMu);

  store_set("updVer", "9.9.9");
  g_updVerRemoved = 0;
  g_lunaPumps = 0;
  app_splash_done = 1;
  g_idle = 10;
  g_playerOpen = 0;

  assert(update_avail() == NULL);
  assert(update_note_count() == 0);
  assert(update_state() == UPD_IDLE);
  update_check(0);
  update_check(1);
  update_install();

  for (int i = 0; i < 30; i++) {
    fakeNow += 1000.0; /* crosses startup >8 s and 6-hour interval many times */
    update_tick(0.1f);
    net_pump();
  }
  assert(net_pending() == 0);
  assert(g_updVerRemoved >= 1);
  assert(!*store_get("updVer", ""));
  assert(update_avail() == NULL);
  assert(g_lunaPumps == 30);

  pthread_mutex_lock(&srvMu);
  int hitsAfter = totalHttpHits;
  pthread_mutex_unlock(&srvMu);
  assert(hitsAfter == hitsBefore);

  /* USB capsule notice still works (fades in over 0.3 s) */
  update_notice("USB drive ready", "USB", on_usb_notice);
  update_tick(0.1f);
  update_tick(0.25f);
  assert(update_notice_key() == 1);
  assert(g_noticeFired == 1);
  printf("PASS test_no_update_check\n");
}

int main(int argc, char **argv) {
  snprintf(g_dataDir, sizeof g_dataDir, "%s", argc > 1 ? argv[1] : ".");
  snprintf(g_assetDir, sizeof g_assetDir, "%s", argc > 1 ? argv[1] : ".");
  g_store = cJSON_CreateObject();
  srv_start();
  snprintf(g_url, sizeof g_url, "http://127.0.0.1:%d", srvPort);
  assert(net_init(NULL));

  test_source_isolation();
  test_silent_cancel_frees_worker();
  test_cancel_all_states_and_logs();
  test_streams_leave_and_reopen();
  test_no_update_check();

  srv_stop_all();
  cJSON_Delete(g_store);
  printf("ALL sources/cancel/update tests PASSED\n");
  return 0;
}
