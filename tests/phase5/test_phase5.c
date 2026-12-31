/* Phase 5 native test suite:
   1. 30-day TorBox freshness vs 5-minute / explicit-only rules for other providers,
      still obeying no-store, no-cache, must-revalidate, max-age, Age, and Expires.
   2. vcstore 30-day KEEP_SECONDS retention (29 days survives reload; 31 days pruned).
   3. vcstore vcs_s_update_request() + duplicate cleanup + durable vcs_s_flush_index().
   4. vc_renew_stream_ok() filename / URL / eligibility / p2p / header guards.
   5. Real stremio.c sb_renew_stream() + sb_remember_stream() TorBox renewal flow. */
#undef NDEBUG
#include <SDL2/SDL.h>
#include "core/vcrange.h"
#include "core/vcstore.h"
#include "core/stremio.h"
#include "core/store.h"
#include "core/progress.h"
#include "core/net.h"
#include "core/profiles.h"
#include "core/forcedsubs.h"
#include "core/traktwatch.h"
#include "cJSON.h"
#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#define MIB 1048576LL
#define MAX_FILES 32
#define MAX_BLOCKS 2048

/* Match vcstore.c Index layout strictly to verify 29-day vs 31-day KEEP_SECONDS on disk. */
typedef struct {
  int64_t start;
  uint32_t length, crc;
  uint16_t owner, startup;
  uint32_t reserved;
} TestBlock;
typedef struct {
  uint32_t magic;
  uint32_t version;
  VcsFile file[MAX_FILES];
  TestBlock block[MAX_BLOCKS];
  uint32_t crc;
} TestIndex;

/* ---- Mock environment for vcstore.c and stremio.c ---- */
static long long g_internal_free = 4LL << 30;
long long store_free_bytes(void) { return g_internal_free; }
long long vcs_usb_free_bytes(const char *dir) { (void)dir; return 8LL << 30; }

static cJSON *g_state;
static const char *g_profile = "main";
static NetCb g_net_cb;
static void *g_net_ud;
static Stream g_renewed;
static int g_replies, g_addon_disabled;

cJSON *store_node(const char *key) { return cJSON_GetObjectItemCaseSensitive(g_state, key); }
void store_set_node(const char *key, cJSON *v) {
  if (store_node(key) == v) return;
  cJSON_DeleteItemFromObjectCaseSensitive(g_state, key);
  cJSON_AddItemToObject(g_state, key, v);
}
const char *store_get(const char *key, const char *def) {
  return g_addon_disabled && !strcmp(key, "adOn_torbox-addon") ? "false" : def;
}
const char *profiles_active(void) { return g_profile; }
int forcedsubs_entry(const cJSON *e, const char *label) { (void)e; (void)label; return 0; }
cJSON *net_json(const unsigned char *p) { return cJSON_Parse((const char *)p); }
void net_json_free(cJSON *j) { cJSON_Delete(j); }
unsigned net_get_timeout(const char *url, int ms, NetCb cb, void *ud) {
  (void)url;
  assert(!g_net_cb && ms == 12000);
  g_net_cb = cb; g_net_ud = ud;
  return 1;
}
unsigned net_get_source(const char *url, int ms, NetCb cb, void *ud) {
  (void)url; (void)ms; (void)cb; (void)ud; return 0;
}
unsigned net_get_slow_cancel(const char *url, int ms, NetCb cb, void *ud) {
  (void)url; (void)ms; (void)cb; (void)ud; return 0;
}
void net_cancel(unsigned id) { (void)id; }
void net_cur_timing(unsigned *waitMs, unsigned *runMs) {
  if (waitMs) *waitMs = 0;
  if (runMs) *runMs = 0;
}
/* Minimal sibling stubs so stremio.c links cleanly on Windows COFF and Linux ELF. */
const char *T(const char *s) { return s ? s : ""; }
const char *T1(const char *s, const char *k, const char *v) { (void)k; (void)v; return s ? s : ""; }
const char *T2(const char *s, const char *k1, const char *v1, const char *k2, const char *v2) {
  (void)k1; (void)v1; (void)k2; (void)v2; return s ? s : "";
}
int store_person_on(void) { return 0; }
const char *store_data_dir(void) { return "."; }
void store_remove(const char *k) { (void)k; }
void store_flush(void) {}
void store_set(const char *k, const char *v) { (void)k; (void)v; }
cJSON *store_root_node(const char *k) { (void)k; return NULL; }
void store_root_set_node(const char *k, cJSON *v) { (void)k; cJSON_Delete(v); }
void store_cache_clear(void) {}
unsigned char *store_cache_read(const char *k, size_t *n, double *age) {
  (void)k; if (n) *n = 0; if (age) *age = 0; return NULL;
}
void store_cache_write(const char *k, const void *d, size_t n) { (void)k; (void)d; (void)n; }
unsigned char *cache_read(const char *key, long maxAgeSec, size_t *len) {
  (void)key; (void)maxAgeSec; if (len) *len = 0; return NULL;
}
int cache_file(const char *key, long maxAgeSec, char *path, size_t cap) {
  (void)key; (void)maxAgeSec; if (path && cap) path[0] = 0; return 0;
}
void cache_write(const char *key, const unsigned char *data, size_t len) {
  (void)key; (void)data; (void)len;
}
void progress_reset_cache(void) {}
void progress_path(char *o, size_t c) { if (o && c) o[0] = 0; }
int progress_exists(const char *p) { (void)p; return 0; }
int progress_reconcile_file(const char *p, cJSON *l) { (void)p; (void)l; return 0; }
int progress_save_file(const char *file, const char *id, const char *vid, const char *type,
                       const char *name, double o, double d, long long ts, const char *iso, int sync) {
  (void)file; (void)id; (void)vid; (void)type; (void)name; (void)o; (void)d; (void)ts; (void)iso; (void)sync; return 0;
}
void progress_remove_file(const char *p) { (void)p; }
long long progress_now_ms(char *isoOut, size_t isoCap) {
  if (isoOut && isoCap) isoOut[0] = 0;
  return (long long)time(NULL) * 1000LL;
}
void profiles_account_enter(const char *acct) { (void)acct; }
void profiles_account_leave(void) {}
void profiles_on_switch(void (*hook)(void)) { (void)hook; }
void scrobble_reload(void) {}
int scrobble_state(void) { return 0; }
void scrobble_unlink(void) {}
void tw_reload(void) {}
void tw_forget(void) {}
int tw_on(void) { return 0; }
unsigned tw_ver(void) { return 0; }
int tw_movie(const char *id) { (void)id; return 0; }
int tw_show_known(const char *id) { (void)id; return 0; }
int tw_ep(const char *id, int s, int e) { (void)id; (void)s; (void)e; return 0; }
int tw_plays(const TwPlay **out) { if (out) *out = NULL; return 0; }
const TwPlay *tw_play_of(const char *id) { (void)id; return NULL; }
void tw_mark_movie(const char *id, int on) { (void)id; (void)on; }
void tw_mark_eps(const char *id, const int *se, int n, int on) { (void)id; (void)se; (void)n; (void)on; }
void traktrows_forget(void) {}
int traktrows_defs(CatalogDef *out, int max) { (void)out; (void)max; return 0; }
int traktrows_is(const char *url) { (void)url; return 0; }
void traktrows_fetch(const char *url, void (*cb)(ItemList *, int, void *), void *ud) { (void)url; (void)cb; (void)ud; }
void notify_refresh(void) {}
int notify_new(const cJSON *it, char *vid, size_t cap, double *at) { (void)it; (void)vid; (void)cap; (void)at; return 0; }
int notify_cw_hidden(const cJSON *it, double newest) { (void)it; (void)newest; return 0; }
void profsync_init(void) {}
void profcarry_lib_changed(const cJSON *it) { (void)it; }
int profcarry_ours(const char *id) { (void)id; return 0; }
void profcarry_seen(const char *id, double mt) { (void)id; (void)mt; }
void profcarry_fetch(void) {}
void vcache_clear(int notify) { (void)notify; }
unsigned net_post_json(const char *u, const char *b, NetCb cb, void *ud) { (void)u; (void)b; (void)cb; (void)ud; return 0; }
unsigned net_get(const char *u, NetCb cb, void *ud) { (void)u; (void)cb; (void)ud; return 0; }
unsigned net_get_first(const char *u, NetCb cb, void *ud) { (void)u; (void)cb; (void)ud; return 0; }
unsigned net_file(const char *p, NetCb cb, void *ud) { (void)p; (void)cb; (void)ud; return 0; }
int net_running_ms(unsigned tok) { (void)tok; return 0; }
void plat_thread_background(int n) { (void)n; }
void store_delete_all(void) {}
void store_cache_purge(int d) { (void)d; }

static void on_renew(const Stream *s, void *ud) {
  assert(ud == &g_replies);
  g_replies++;
  memset(&g_renewed, 0, sizeof g_renewed);
  if (s) g_renewed = *s;
}
static void deliver(int status, const char *body) {
  int before = g_replies;
  assert(g_net_cb);
  NetCb cb = g_net_cb; void *ud = g_net_ud;
  g_net_cb = NULL; g_net_ud = NULL;
  cb(status, (const unsigned char *)body, strlen(body), ud);
  assert(g_replies == before + 1);
}

static VcsFile make_file(int id, int reqId, long long size, long long now) {
  VcsFile f = {0};
  f.kind = 2; /* TORBOX */
  f.scope.b[0] = (unsigned char)id;
  f.request.b[0] = (unsigned char)reqId;
  f.validator.b[0] = (unsigned char)(id ^ 0x55);
  f.prefix.b[0] = (unsigned char)(id ^ 0xaa);
  f.size = size;
  f.checked = now;
  f.used = now;
  f.freshUntil = now + VC_TORBOX_FRESH_MAX;
  f.bookmark = 8 * MIB;
  f.positionMs = 120000;
  return f;
}

static void fill_pat(unsigned char *buf, int len, unsigned char seed) {
  for (int i = 0; i < len; i++) buf[i] = (unsigned char)((i * 37 + seed * 13 + 7) & 0xff);
}

static void patch_index_used_age(const char *dir, int64_t ageSec) {
  char p[1200];
  snprintf(p, sizeof p, "%s/index", dir);
  TestIndex *idx = calloc(1, sizeof *idx);
  assert(idx);
  int fd = open(p, O_RDONLY);
  assert(fd >= 0);
  size_t got = 0;
  while (got < sizeof *idx) {
    ssize_t r = read(fd, (unsigned char *)idx + got, sizeof *idx - got);
    assert(r > 0);
    got += (size_t)r;
  }
  close(fd);
  int64_t now = time(NULL);
  for (int i = 0; i < MAX_FILES; i++) {
    if (idx->file[i].size > 0) idx->file[i].used = now - ageSec;
  }
  idx->crc = (uint32_t)crc32(0, (const unsigned char *)idx, (uInt)offsetof(TestIndex, crc));
  fd = open(p, O_WRONLY | O_TRUNC);
  assert(fd >= 0);
  size_t put = 0;
  while (put < sizeof *idx) {
    ssize_t w = write(fd, (const unsigned char *)idx + put, sizeof *idx - put);
    assert(w > 0);
    put += (size_t)w;
  }
  assert(fsync(fd) == 0);
  assert(close(fd) == 0);
  free(idx);
}

/* 1. 30-day TorBox freshness vs 5-minute / explicit-only non-TorBox rules */
static void test_30day_freshness_vs_other_providers(void) {
  VcReply r;
  int rev = 0;

  /* No max-age/Expires: TorBox gets 30 days; other providers get 0. */
  vc_header("HTTP/1.1 206 Partial Content\r\n", &r);
  vc_header("Content-Range: bytes 0-10/11\r\n", &r);
  vc_header("Cache-Control: private\r\n", &r); vc_header("\r\n", &r);
  assert(vc_reply_ok(&r, 0, 11));
  assert(vc_fresh_seconds(&r, 1, 1000, &rev) == 30LL * 86400 && !rev);
  assert(vc_fresh_seconds(&r, 0, 1000, &rev) == 0 && !rev);

  /* Explicit max-age=3600 + Age=50 + must-revalidate: TorBox gets 3550; other capped at 300. */
  vc_header("HTTP/1.1 206 Partial Content\r\n", &r);
  vc_header("Content-Range: bytes 0-10/11\r\n", &r);
  vc_header("Cache-Control: public, max-age=3600, must-revalidate\r\n", &r);
  vc_header("Age: 50\r\n", &r); vc_header("\r\n", &r);
  assert(vc_fresh_seconds(&r, 1, 1000, &rev) == 3550 && !rev);
  assert(vc_fresh_seconds(&r, 0, 1000, &rev) == 300 && !rev);

  /* Explicit huge max-age=99999999: TorBox capped at 30 days; other capped at 300 s. */
  vc_header("HTTP/1.1 206 Partial Content\r\n", &r);
  vc_header("Content-Range: bytes 0-10/11\r\n", &r);
  vc_header("Cache-Control: public, max-age=99999999\r\n", &r); vc_header("\r\n", &r);
  assert(vc_fresh_seconds(&r, 1, 1000, &rev) == 30LL * 86400 && !rev);
  assert(vc_fresh_seconds(&r, 0, 1000, &rev) == 300 && !rev);

  /* Explicit short max-age=180 on TorBox must still be obeyed! */
  vc_header("HTTP/1.1 206 Partial Content\r\n", &r);
  vc_header("Content-Range: bytes 0-10/11\r\n", &r);
  vc_header("Cache-Control: private, max-age=180\r\n", &r); vc_header("\r\n", &r);
  assert(vc_fresh_seconds(&r, 1, 1000, &rev) == 180 && !rev);

  /* Expires 10 days ahead: TorBox gets 10 days; other capped at 300 s. */
  vc_header("HTTP/1.1 206 Partial Content\r\n", &r);
  vc_header("Content-Range: bytes 0-10/11\r\n", &r);
  vc_header("Date: Sun, 01 Nov 2026 00:00:00 GMT\r\n", &r);
  vc_header("Expires: Wed, 11 Nov 2026 00:00:00 GMT\r\n", &r); vc_header("\r\n", &r);
  assert(vc_fresh_seconds(&r, 1, 1000, &rev) == 10LL * 86400 && !rev);
  assert(vc_fresh_seconds(&r, 0, 1000, &rev) == 300 && !rev);

  /* Strict policy directives must STILL force revalidation / no-store on TorBox. */
  const char *strict[] = {
    "Cache-Control: no-store\r\n",
    "Cache-Control: no-cache\r\n",
    "Cache-Control: no-cache=\"ETag\", max-age=86400\r\n",
    "Cache-Control: private, must-revalidate\r\n",
    "Cache-Control: max-age=0\r\n",
    "Expires: 0\r\n"
  };
  for (unsigned i = 0; i < sizeof strict / sizeof strict[0]; i++) {
    vc_header("HTTP/1.1 206 Partial Content\r\n", &r);
    vc_header("Content-Range: bytes 0-10/11\r\n", &r);
    vc_header(strict[i], &r); vc_header("\r\n", &r);
    assert(vc_fresh_seconds(&r, 1, 1000, &rev) == 0 && rev == 1);
  }
  printf("PASS test_30day_freshness_vs_other_providers\n");
}

/* 2. KEEP_SECONDS = 30 days in vcstore */
static void test_vcstore_30day_retention(const char *root) {
  char dir[1024];
  snprintf(dir, sizeof dir, "%s/keep30", root);
  VcsStore *s = vcs_new(0);
  assert(s && vcs_s_configure(s, dir, 64, 1));
  VcsFile f = make_file(1, 10, 100 * MIB, time(NULL));
  unsigned char *buf = malloc(VCS_BLOCK);
  unsigned char *rd = malloc(VCS_BLOCK);
  assert(buf && rd);
  fill_pat(buf, VCS_BLOCK, 11);
  assert(vcs_s_begin(s, 1, &f, 0));
  assert(vcs_s_put(s, 1, 0, buf, VCS_BLOCK, 1));
  assert(vcs_s_end(s, 1, 0));
  vcs_free(s);

  /* Age 29 days: must survive restore and remain an exact lookup hit! */
  patch_index_used_age(dir, 29LL * 86400);
  s = vcs_new(0);
  assert(s && vcs_s_configure(s, dir, 64, 0));
  VcsFile out = {0};
  assert(vcs_s_lookup(s, &f.scope, &f.request, &out) == 2);
  assert(vcs_s_begin(s, 2, &out, 1));
  assert(vcs_s_read(s, 2, 0, rd, VCS_BLOCK) == VCS_BLOCK && !memcmp(rd, buf, VCS_BLOCK));
  assert(vcs_s_end(s, 2, 0));
  vcs_free(s);

  /* Age 31 days: must be pruned on restore! */
  patch_index_used_age(dir, 31LL * 86400);
  s = vcs_new(0);
  assert(s && vcs_s_configure(s, dir, 64, 0));
  assert(vcs_s_lookup(s, &f.scope, &f.request, &out) == 0);
  vcs_free(s);
  free(buf); free(rd);
  printf("PASS test_vcstore_30day_retention\n");
}

/* 3. vcs_s_update_request() + duplicate cleanup + crash-safe vcs_s_flush_index() */
static void test_vcstore_update_request_and_dedup(const char *root) {
  char dir[1024];
  snprintf(dir, sizeof dir, "%s/updreq", root);
  VcsStore *s = vcs_new(0);
  assert(s && vcs_s_configure(s, dir, 64, 1));
  vcs_s_set_no_auto_checkpoint(s, 1);

  int64_t now = time(NULL);
  VcsFile fOld = make_file(5, 51, 100 * MIB, now);
  VcsFile fDup = make_file(5, 52, 100 * MIB, now - 100);
  fDup.validator.b[1] = 0x77; /* distinct stale entry with same (scope, req2) */

  unsigned char *head = malloc(VCS_BLOCK);
  unsigned char *bm = malloc(VCS_BLOCK);
  unsigned char *rd = malloc(VCS_BLOCK);
  assert(head && bm && rd);
  fill_pat(head, VCS_BLOCK, 51);
  fill_pat(bm, VCS_BLOCK, 52);

  /* Seed stale (scope, req2) entry first, then active (scope, req1) entry. */
  assert(vcs_s_begin(s, 1, &fDup, 0));
  assert(vcs_s_put(s, 1, 0, bm, VCS_BLOCK, 1));
  assert(vcs_s_end(s, 1, 0));

  assert(vcs_s_begin(s, 2, &fOld, 0));
  assert(vcs_s_put(s, 2, 0, head, VCS_BLOCK, 1));
  assert(vcs_s_put(s, 2, 8 * MIB, bm, VCS_BLOCK, 0));
  assert(vcs_s_end(s, 2, 0));

  /* Reopen (scope, req1) in reuse mode, verify vcs_s_get_file(), update request -> req2, flush index. */
  VcsFile out = {0};
  assert(vcs_s_lookup(s, &fOld.scope, &fOld.request, &out) == 2);
  assert(vcs_s_begin(s, 3, &out, 1));
  VcsFile cur = {0};
  assert(vcs_s_get_file(s, 3, &cur) && cur.size == fOld.size);
  assert(vcs_s_update_request(s, 3, &fDup.request));
  vcs_s_freshness(s, 3, now + 5, now + 5 + VC_TORBOX_FRESH_MAX, 0);
  assert(vcs_s_flush_index(s, 3));
  /* Intentionally free WITHOUT calling vcs_s_end() to simulate app kill right after renewal! */
  vcs_free(s);

  /* Reload store fresh from disk: (scope, req2) must be exact hit 2 with original head + bm intact! */
  VcsStore *s2 = vcs_new(0);
  assert(s2 && vcs_s_configure(s2, dir, 64, 0));
  memset(&out, 0, sizeof out);
  assert(vcs_s_lookup(s2, &fOld.scope, &fDup.request, &out) == 2);
  assert(out.freshUntil == now + 5 + VC_TORBOX_FRESH_MAX);
  assert(!memcmp(&out.validator, &fOld.validator, sizeof(VcsHash)));
  /* Old request hash must no longer be an exact hit (only scope match 1). */
  VcsFile outOld = {0};
  assert(vcs_s_lookup(s2, &fOld.scope, &fOld.request, &outOld) == 1);
  assert(vcs_s_begin(s2, 4, &out, 1));
  assert(vcs_s_read(s2, 4, 0, rd, VCS_BLOCK) == VCS_BLOCK && !memcmp(rd, head, VCS_BLOCK));
  assert(vcs_s_read(s2, 4, 8 * MIB, rd, VCS_BLOCK) == VCS_BLOCK && !memcmp(rd, bm, VCS_BLOCK));
  /* Verify vcs_s_update_validator() updates kind + validator + freshness and honors restrictions. */
  VcsHash newVal = {0};
  memset(newVal.b, 0xA5, sizeof newVal.b);
  vcs_s_update_validator(s2, 4, 2, &newVal, now + 10, now + 10 + VC_TORBOX_FRESH_MAX, 0);
  assert(vcs_s_get_file(s2, 4, &cur));
  assert(cur.kind == 2 && !memcmp(&cur.validator, &newVal, sizeof newVal));
  assert(cur.freshUntil == now + 10 + VC_TORBOX_FRESH_MAX && !cur.revalidate);
  vcs_s_restrict(s2, 4, 0, 1);
  vcs_s_update_validator(s2, 4, 1, &fOld.validator, now + 20, now + 20 + VC_TORBOX_FRESH_MAX, 0);
  assert(vcs_s_get_file(s2, 4, &cur));
  assert(cur.kind == 1 && !memcmp(&cur.validator, &fOld.validator, sizeof(VcsHash)));
  assert(cur.revalidate == 1 && cur.freshUntil == 0);
  assert(vcs_s_end(s2, 4, 0));
  /* Reload fresh from disk to confirm updated validator persisted. */
  assert(vcs_s_lookup(s2, &fOld.scope, &fDup.request, &out) == 2);
  assert(out.kind == 1 && !memcmp(&out.validator, &fOld.validator, sizeof(VcsHash)) && out.revalidate == 1);
  /* Verify vcs_s_flush_index() failure sets blocked and vcs_s_get_file() /
     vcs_s_update_request() fail cleanly on a blocked store without crashing. */
  assert(vcs_s_begin(s2, 5, &out, 1));
  char blockIdx[1200];
  snprintf(blockIdx, sizeof blockIdx, "%s/index.new", dir);
  assert(mkdir(blockIdx, 0700) == 0); /* make open("index.new", O_WRONLY|O_CREAT) fail with EISDIR */
  assert(!vcs_s_flush_index(s2, 5));
  assert(vcs_s_blocked(s2));
  assert(!vcs_s_get_file(s2, 5, &cur));
  assert(!vcs_s_update_request(s2, 5, &fOld.request));
  (void)vcs_s_end(s2, 5, 0);
  (void)rmdir(blockIdx);
  vcs_free(s2);
  free(head); free(bm); free(rd);
  printf("PASS test_vcstore_update_request_and_dedup\n");
}

/* 4. vc_renew_stream_ok() guards */
static void test_renew_stream_acceptance_guards(void) {
  const char *oldUrl = "https://edge1.tb-cdn.pw/dl/oldtoken/film.mkv";
  const char *newUrl = "https://edge2.tb-cdn.earth/dl/newtoken/film.mkv";
  assert(vc_renew_stream_ok("film.mkv", oldUrl, "film.mkv", newUrl, "", "", 0));
  assert(vc_renew_stream_ok("film.mkv", oldUrl, "film.mkv", newUrl, "User-Agent: TV\n", "", 0));
  /* Filename mismatch or empty filename rejected */
  assert(!vc_renew_stream_ok("film.mkv", oldUrl, "other.mkv", newUrl, "", "", 0));
  assert(!vc_renew_stream_ok("", oldUrl, "", newUrl, "", "", 0));
  assert(!vc_renew_stream_ok("film.mkv", oldUrl, "", newUrl, "", "", 0));
  /* Same URL rejected */
  assert(!vc_renew_stream_ok("film.mkv", oldUrl, "film.mkv", oldUrl, "", "", 0));
  /* P2P, response headers, ineligible URLs, or credential/range headers rejected */
  assert(!vc_renew_stream_ok("film.mkv", oldUrl, "film.mkv", newUrl, "", "", 1));
  assert(!vc_renew_stream_ok("film.mkv", oldUrl, "film.mkv", newUrl, "", "X-Resp: 1\n", 0));
  assert(!vc_renew_stream_ok("film.mkv", oldUrl, "film.mkv", "http://127.0.0.1/film.mkv", "", "", 0));
  assert(!vc_renew_stream_ok("film.mkv", oldUrl, "film.mkv", "https://edge2.tb-cdn.earth/live.m3u8", "", "", 0));
  assert(!vc_renew_stream_ok("film.mkv", oldUrl, "film.mkv", newUrl, "Authorization: Bearer x\n", "", 0));
  printf("PASS test_renew_stream_acceptance_guards\n");
}

/* 5. Real stremio.c sb_renew_stream() + sb_remember_stream() TorBox flow */
static void test_stremio_torbox_renewal_flow(void) {
  const char *base = "https://torbox.addon.test/cfg/manifest.json";
  const char *oldUrl = "https://edge1.tb-cdn.pw/dl/oldtoken/remux.mkv";
  const char *newUrl = "https://edge2.tb-cdn.earth/dl/newtoken/remux.mkv";
  g_state = cJSON_Parse("{\"user\":{\"_id\":\"U1\"},\"addons\":[{\"transportUrl\":\"https://torbox.addon.test/cfg/manifest.json\","
                        "\"manifest\":{\"id\":\"torbox-addon\",\"name\":\"TorBox\",\"resources\":[\"stream\"],\"types\":[\"movie\"]}}]}");
  assert(g_state);
  Stream orig = {0}, got = {0};
  strcpy(orig.addon, "TorBox");
  strcpy(orig.filename, "Movie.2025.2160p.REMUX.mkv");
  strcpy(orig.url, oldUrl);
  strcpy(orig.hash, "abc123");
  orig.size = 59000000000.0;
  sb_remember_stream("tt4154756", "tt4154756", &orig);
  assert(sb_resume_stream("tt4154756", "tt4154756", &got) && !strcmp(got.url, oldUrl));
  assert(!strcmp(sb_stream_transport("TorBox"), base));

  /* Valid renewed TorBox stream accepted and saved */
  const char *good = "{\"streams\":[{\"url\":\"https://edge2.tb-cdn.earth/dl/newtoken/remux.mkv\","
                     "\"behaviorHints\":{\"filename\":\"Movie.2025.2160p.REMUX.mkv\",\"videoSize\":59000000000,\"videoHash\":\"abc123\"}}]}";
  assert(sb_renew_stream("movie", "tt4154756", &orig, on_renew, &g_replies));
  deliver(200, good);
  assert(!strcmp(g_renewed.url, newUrl));
  assert(vc_renew_stream_ok(orig.filename, orig.url, g_renewed.filename, g_renewed.url,
                            g_renewed.hdrs, g_renewed.rhdrs, g_renewed.p2p));
  sb_remember_stream("tt4154756", "tt4154756", &g_renewed);
  assert(sb_resume_stream("tt4154756", "tt4154756", &got) && !strcmp(got.url, newUrl));

  /* Filename mismatch rejected */
  const char *wrongFn = "{\"streams\":[{\"url\":\"https://edge2.tb-cdn.earth/dl/newtoken/remux.mkv\","
                        "\"behaviorHints\":{\"filename\":\"Different.mkv\",\"videoSize\":59000000000,\"videoHash\":\"abc123\"}}]}";
  assert(sb_renew_stream("movie", "tt4154756", &orig, on_renew, &g_replies));
  deliver(200, wrongFn);
  assert(!g_renewed.url[0]);

  /* Size mismatch rejected */
  const char *wrongSz = "{\"streams\":[{\"url\":\"https://edge2.tb-cdn.earth/dl/newtoken/remux.mkv\","
                        "\"behaviorHints\":{\"filename\":\"Movie.2025.2160p.REMUX.mkv\",\"videoSize\":58000000000,\"videoHash\":\"abc123\"}}]}";
  assert(sb_renew_stream("movie", "tt4154756", &orig, on_renew, &g_replies));
  deliver(200, wrongSz);
  assert(!g_renewed.url[0]);

  /* Addon error (503) rejected */
  assert(sb_renew_stream("movie", "tt4154756", &orig, on_renew, &g_replies));
  deliver(503, "");
  assert(!g_renewed.url[0]);

  /* Profile switch mid-renewal rejected */
  assert(sb_renew_stream("movie", "tt4154756", &orig, on_renew, &g_replies));
  g_profile = "other";
  deliver(200, good);
  assert(!g_renewed.url[0]);
  g_profile = "main";

  /* Disabled addon rejected */
  g_addon_disabled = 1;
  assert(!sb_renew_stream("movie", "tt4154756", &orig, on_renew, &g_replies));
  g_addon_disabled = 0;

  cJSON_Delete(g_state);
  g_state = NULL;
  printf("PASS test_stremio_torbox_renewal_flow\n");
}

int main(int argc, char **argv) {
  assert(argc == 2);
  test_30day_freshness_vs_other_providers();
  test_vcstore_30day_retention(argv[1]);
  test_vcstore_update_request_and_dedup(argv[1]);
  test_renew_stream_acceptance_guards();
  test_stremio_torbox_renewal_flow();
  printf("ALL PHASE 5 TESTS PASSED\n");
  return 0;
}
