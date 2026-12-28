/* Phase 2 verification suite:
   1. Per-profile progress sidecar (progress.json / progress-<id>.json):
      - Periodic 10 s saves (force == 0) write < 1 KB sidecar without rewriting state.json.
      - Pause/Back/credits/end saves (force == 1) write both sidecar and state.json.
      - Startup reconciliation: newer sidecar wins, newer state.json wins, missing title restored,
        max-4 title cap keeps newest entries.
      - Corrupt / truncated / empty / NUL-embedded / oversized / bad-schema sidecars are ignored
        without losing or dirtying state.json.
      - Multi-profile isolation, switching reconciliation, profile deletion, and logout cleanup.
      - Latest-wins race protection between async 10 s writes and synchronous background saves.
   2. WI-114 utimensat() 1-hour throttle in store.c::cache_read().
   3. 3a (WI-038 / ResumeGuard): early Back & failed resume jump never clobber saved place;
      failed jump retries once (never twice); reaching target or explicit user seek unlocks saves.
   4. 3b (Samsung background save): synchronous sidecar write from a background/host thread while
      the main thread is idle persists durably across restart.
   5. 3c (MarkedGuard): clears P.marked after sustained normal playback well before credits,
      never in/near credits or while paused. */

#include <SDL2/SDL.h>
#include "core/store.h"
#include "core/progress.h"
#include "core/profiles.h"
#include "core/stremio.h"
#include "core/net.h"
#include "core/play_guard.h"
#include "core/traktwatch.h"
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>

extern int test_utimensat_calls(void);
extern void test_utimensat_reset(void);
#ifdef _WIN32
extern void test_set_fake_atime(const char *path, time_t at);
#endif

/* ---- minimal platform / sibling module stubs for standalone linking ---- */
static unsigned stubTicks = 1000;
Uint32 SDL_GetTicks(void) { return stubTicks; }
void plat_thread_background(int n) { (void)n; }
const char *T(const char *s) { return s ? s : ""; }
const char *T1(const char *s, const char *k, const char *v) { (void)k; (void)v; return s ? s : ""; }
const char *T2(const char *s, const char *k1, const char *v1, const char *k2, const char *v2) {
  (void)k1; (void)v1; (void)k2; (void)v2; return s ? s : "";
}
int sb_random(unsigned char *out, size_t n) {
  static unsigned s = 0x12345678u;
  for (size_t i = 0; i < n; i++) { s = s * 1664525u + 1013904223u; out[i] = (unsigned char)(s >> 16); }
  return 1;
}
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
void traktrows_fetch(const char *url, void (*cb)(ItemList *, int, void *), void *ud) {
  (void)url; (void)cb; (void)ud;
}
void notify_refresh(void) {}
int notify_new(const cJSON *it, char *vid, size_t cap, double *at) {
  (void)it; (void)vid; (void)cap; (void)at; return 0;
}
int notify_cw_hidden(const cJSON *it, double newest) { (void)it; (void)newest; return 0; }
void profsync_init(void) {}
void profcarry_lib_changed(const cJSON *it) { (void)it; }
int profcarry_ours(const char *id) { (void)id; return 0; }
void profcarry_seen(const char *id, double mt) { (void)id; (void)mt; }
void profcarry_fetch(void) {}
void vcache_clear(int notify) { (void)notify; }
int vc_eligible(const char *url, const char *hdrs) { (void)url; (void)hdrs; return 1; }
int forcedsubs_entry(const cJSON *o, const char *label) { (void)o; (void)label; return 0; }
static int netPosts;
unsigned net_post_json(const char *url, const char *body, NetCb cb, void *ud) {
  (void)url; (void)body; (void)cb; (void)ud;
  netPosts++;
  return (unsigned)netPosts;
}
unsigned net_get(const char *url, NetCb cb, void *ud) { (void)url; (void)cb; (void)ud; return 0; }
unsigned net_get_first(const char *url, NetCb cb, void *ud) { (void)url; (void)cb; (void)ud; return 0; }
unsigned net_get_timeout(const char *url, int ms, NetCb cb, void *ud) {
  (void)url; (void)ms; (void)cb; (void)ud; return 0;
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
unsigned net_file(const char *path, NetCb cb, void *ud) { (void)path; (void)cb; (void)ud; return 0; }
int net_running_ms(unsigned tok) { (void)tok; return 0; }
cJSON *net_json(const unsigned char *b) { return b ? cJSON_Parse((const char *)b) : NULL; }
void net_json_free(cJSON *j) { cJSON_Delete(j); }

/* ---- test harness helpers ---- */
static char baseDir[900];
static int caseSeq;

static void next_dir(char *out, size_t cap) {
  snprintf(out, cap, "%s/c%d", baseDir, ++caseSeq);
  mkdir(out, 0755);
  store_person_attach(NULL, NULL);
  progress_reset_cache();
  store_init(out);
}

static char *read_text(const char *path, size_t *outLen) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (n < 0) { fclose(f); return NULL; }
  char *b = malloc((size_t)n + 1);
  assert(b != NULL);
  size_t g = fread(b, 1, (size_t)n, f);
  fclose(f);
  b[g] = 0;
  if (outLen) *outLen = g;
  return b;
}

static void write_raw(const char *path, const void *buf, size_t len) {
  FILE *f = fopen(path, "wb");
  assert(f != NULL);
  if (len) assert(fwrite(buf, 1, len, f) == len);
  assert(fclose(f) == 0);
}

static Item make_movie(const char *id, const char *name) {
  Item it;
  memset(&it, 0, sizeof it);
  snprintf(it.id, sizeof it.id, "%s", id);
  snprintf(it.type, sizeof it.type, "movie");
  snprintf(it.name, sizeof it.name, "%s", name);
  return it;
}

static double item_offset(const char *id) {
  cJSON *l = lib_get(id);
  if (!l) return -1;
  const cJSON *s = cJSON_GetObjectItemCaseSensitive(l, "state");
  if (!cJSON_IsObject(s)) return -1;
  const cJSON *to = cJSON_GetObjectItemCaseSensitive(s, "timeOffset");
  return cJSON_IsNumber(to) ? to->valuedouble : -1;
}

/* 1. Periodic 10 s saves write tiny progress.json and NEVER rewrite state.json */
static void test_periodic_sidecar_no_state_rewrite(void) {
  char dir[1024], stPath[1100], pgPath[1100];
  next_dir(dir, sizeof dir);
  snprintf(stPath, sizeof stPath, "%s/state.json", dir);
  snprintf(pgPath, sizeof pgPath, "%s/progress.json", dir);

  /* Seed a non-trivial library (~120 KB) in state.json to simulate a real user. */
  cJSON *lib = cJSON_CreateObject();
  for (int i = 0; i < 400; i++) {
    char id[32];
    snprintf(id, sizeof id, "tt%07d", 1000000 + i);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "_id", id);
    cJSON_AddStringToObject(o, "name", "Library Film Padding Title For Realistic State Size");
    cJSON_AddStringToObject(o, "type", "movie");
    cJSON_AddStringToObject(o, "poster", "https://images.metahub.space/poster/medium/tt1000000/img");
    cJSON_AddStringToObject(o, "_mtime", "2026-01-01T00:00:00.000Z");
    cJSON_AddBoolToObject(o, "removed", 0);
    cJSON_AddBoolToObject(o, "temp", 0);
    cJSON *s = cJSON_CreateObject();
    cJSON_AddNumberToObject(s, "timeOffset", 0);
    cJSON_AddNumberToObject(s, "duration", 7200000);
    cJSON_AddStringToObject(s, "video_id", id);
    cJSON_AddStringToObject(s, "lastWatched", "2026-01-01T00:00:00.000Z");
    cJSON_AddItemToObject(o, "state", s);
    cJSON_AddItemToObject(lib, id, o);
  }
  store_set_node("lib", lib);
  store_flush_now();

  size_t stLen = 0;
  char *stBefore = read_text(stPath, &stLen);
  assert(stBefore != NULL && stLen > 100000);

  long long stBytes0 = 0, caBytes0 = 0;
  store_bytes_written(&stBytes0, &caBytes0);

  Item m = make_movie("tt1000000", "Library Film Padding Title For Realistic State Size");
  /* Simulate 20 periodic 10 s saves (force == 0). */
  for (int tick = 1; tick <= 20; tick++) {
    stubTicks += 10000;
    lib_set_progress(m.id, &m, m.id, tick * 10000.0, 7200000.0, 0);
    store_pump();
    store_writes_wait();
  }
  /* Even an explicit store_flush_now() must NOT rewrite state.json because R.dirty stayed 0. */
  store_flush_now();

  long long stBytes1 = 0, caBytes1 = 0;
  store_bytes_written(&stBytes1, &caBytes1);
  long long delta = stBytes1 - stBytes0;
  /* 20 writes of ~250 B sidecar = ~5 KB total, vs 20 * >100 KB = >2 MB before! */
  assert(delta > 0 && delta < 16384);

  size_t pgLen = 0;
  char *pgTxt = read_text(pgPath, &pgLen);
  assert(pgTxt != NULL && pgLen > 40 && pgLen < 512);
  free(pgTxt);

  /* state.json on disk is completely unchanged during periodic ticks. */
  size_t stLenAfter = 0;
  char *stAfter = read_text(stPath, &stLenAfter);
  assert(stAfter != NULL && stLenAfter == stLen && memcmp(stBefore, stAfter, stLen) == 0);
  free(stBefore);
  free(stAfter);

  /* Now force == 1 (pause / Back) MUST flush state.json too. */
  stubTicks += 5000;
  lib_set_progress(m.id, &m, m.id, 210000.0, 7200000.0, 1);
  store_flush_now();
  long long stBytes2 = 0, caBytes2 = 0;
  store_bytes_written(&stBytes2, &caBytes2);
  assert(stBytes2 - stBytes1 >= (long long)stLen);
  printf("PASS test_periodic_sidecar_no_state_rewrite (20 ticks = %lld B vs state %zu B)\n", delta, stLen);
}

/* 2. Startup reconciliation: newer sidecar wins, newer state.json wins, brand-new item restored, max-4 eviction */
static void test_startup_reconciliation_and_cap(void) {
  char dir[1024], pgPath[1100];
  next_dir(dir, sizeof dir);
  snprintf(pgPath, sizeof pgPath, "%s/progress.json", dir);

  Item m1 = make_movie("tt0000001", "Sidecar Newer");
  Item m2 = make_movie("tt0000002", "State Newer");
  Item m3 = make_movie("tt0000003", "Crash Only Movie");

  /* Save m1 and m2 into state.json via force == 1 (also populates progress.json at 100 s and 200 s). */
  lib_set_progress(m1.id, &m1, m1.id, 100000.0, 7200000.0, 1);
  lib_set_progress(m2.id, &m2, m2.id, 200000.0, 7200000.0, 1);
  store_flush_now();

  /* Mark m2 watched in state.json AFTER progress.json recorded 200 s -> state.json (0 s) is newer than sidecar. */
  cJSON *l2 = lib_get(m2.id);
  assert(l2 != NULL);
  lib_set_movie_watched(l2, 1); /* sets timeOffset = 0 with a strictly newer monotonic ms timestamp */
  store_flush_now();

  /* Now advance m1 with force == 0 (sidecar 450 s > state.json 100 s) and add m3 (absent from state.json on disk). */
  lib_set_progress(m1.id, &m1, m1.id, 450000.0, 7200000.0, 0);
  lib_set_progress(m3.id, &m3, m3.id, 330000.0, 6000000.0, 0);
  store_writes_wait(); /* NO store_flush_now() -> simulates hard kill/crash before state.json save */

  /* Cold restart from disk */
  progress_reset_cache();
  store_init(dir);
  sb_init();

  /* m1: sidecar (450 s) was newer than state.json (100 s) -> 450 s wins */
  assert(fabs(item_offset(m1.id) - 450000.0) < 1.0);
  /* m2: state.json mark-watched (0 s) was newer than progress.json (200 s) -> 0 s wins (never resurrected!) */
  assert(fabs(item_offset(m2.id) - 0.0) < 1.0);
  /* m3: absent from state.json, present in sidecar -> restored with metahub poster and temp=true */
  assert(fabs(item_offset(m3.id) - 330000.0) < 1.0);
  cJSON *l3 = lib_get(m3.id);
  assert(l3 != NULL && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(l3, "temp")));
  assert(strstr(cJSON_GetObjectItemCaseSensitive(l3, "poster")->valuestring, "tt0000003") != NULL);

  /* Max-4 cap check: save 6 distinct titles; oldest 2 evicted, newest 4 retained. */
  progress_reset_cache();
  for (int i = 1; i <= 6; i++) {
    char id[32], nm[32];
    snprintf(id, sizeof id, "tt900000%d", i);
    snprintf(nm, sizeof nm, "Film %d", i);
    assert(progress_save_file(pgPath, id, id, "movie", nm, i * 60000.0, 7200000.0, 0, NULL, 1));
  }
  cJSON *freshLib = cJSON_CreateObject();
  int applied = progress_reconcile_file(pgPath, freshLib);
  assert(applied == 4);
  assert(cJSON_GetObjectItemCaseSensitive(freshLib, "tt9000001") == NULL);
  assert(cJSON_GetObjectItemCaseSensitive(freshLib, "tt9000002") == NULL);
  assert(cJSON_GetObjectItemCaseSensitive(freshLib, "tt9000003") != NULL);
  assert(cJSON_GetObjectItemCaseSensitive(freshLib, "tt9000006") != NULL);
  cJSON_Delete(freshLib);
  printf("PASS test_startup_reconciliation_and_cap\n");
}

/* 3. Damaged, half-written, NUL-corrupted, wrong-version, bad-field sidecars are ignored safely */
static void test_damaged_progress_files_ignored(void) {
  char dir[1024], pgPath[1100];
  next_dir(dir, sizeof dir);
  snprintf(pgPath, sizeof pgPath, "%s/progress.json", dir);

  Item m = make_movie("tt0111161", "Protected Film");
  lib_set_progress(m.id, &m, m.id, 900000.0, 8520000.0, 1);
  store_flush_now();

  const char *badJson[] = {
    "",                                                                 /* empty (0 B) */
    "{",                                                                /* truncated */
    "{\"v\":1,\"items\":{\"tt0111161\":{\"vid\":\"tt0111161\",\"to\":", /* half-written */
    "{\"v\":2,\"items\":{\"tt0111161\":{\"vid\":\"tt0111161\",\"to\":1000,\"dur\":8520000,\"ts\":9999999999999,\"iso\":\"2099-01-01T00:00:00.000Z\"}}}", /* wrong schema v */
    "{\"v\":1,\"items\":[]}",                                           /* items not object */
    "{\"v\":1,\"items\":{\"tt0111161\":{\"vid\":\"tt0111161\",\"to\":-50,\"dur\":8520000,\"ts\":9999999999999,\"iso\":\"2099-01-01T00:00:00.000Z\"}}}", /* negative offset */
    "{\"v\":1,\"items\":{\"tt0111161\":{\"vid\":\"tt0111161\",\"to\":1000,\"dur\":8520000,\"ts\":9999999999999,\"iso\":\"not-a-date\"}}}", /* invalid ISO */
  };

  for (size_t i = 0; i < sizeof badJson / sizeof *badJson; i++) {
    write_raw(pgPath, badJson[i], strlen(badJson[i]));
    progress_reset_cache();
    store_init(dir);
    sb_init();
    assert(fabs(item_offset(m.id) - 900000.0) < 1.0);
  }

  /* Embedded NUL byte corruption */
  const char nulBuf[] = "{\"v\":1,\"items\":\0{\"tt0111161\":{}}}";
  write_raw(pgPath, nulBuf, sizeof nulBuf - 1);
  progress_reset_cache();
  store_init(dir);
  sb_init();
  assert(fabs(item_offset(m.id) - 900000.0) < 1.0);

  /* Oversized (> 64 KB) garbage file */
  size_t bigSz = 70000;
  char *big = malloc(bigSz);
  assert(big != NULL);
  memset(big, 'A', bigSz);
  write_raw(pgPath, big, bigSz);
  free(big);
  progress_reset_cache();
  store_init(dir);
  sb_init();
  assert(fabs(item_offset(m.id) - 900000.0) < 1.0);

  printf("PASS test_damaged_progress_files_ignored\n");
}

/* 4. Multi-profile isolation, switch reconciliation, deletion, and logout cleanup */
static void test_profiles_and_logout(void) {
  char dir[1024];
  next_dir(dir, sizeof dir);

  cJSON *u = cJSON_CreateObject();
  cJSON_AddStringToObject(u, "_id", "acct0001");
  cJSON_AddStringToObject(u, "email", "user@example.com");
  store_set_node("user", u);
  store_set("authKey", "tok");
  sb_profiles_init();
  profiles_account_enter("acct0001");

  char kid[16] = "";
  assert(profiles_add("Guest", 123, 1, kid, sizeof kid));
  assert(kid[0] != 0);

  /* Save progress on main */
  Item m = make_movie("tt0241527", "Main Movie");
  lib_set_progress(m.id, &m, m.id, 120000.0, 7200000.0, 0);
  store_writes_wait();
  char mainPf[1200];
  progress_path(mainPf, sizeof mainPf);
  assert(strstr(mainPf, "/progress.json") != NULL);
  assert(progress_exists(mainPf));

  /* Switch to extra profile */
  assert(profiles_use(kid));
  for (int i = 0; i < 400 && profiles_switching(); i++) { usleep(2000); profiles_tick(); }
  assert(store_person_on());

  char kidPf[1200];
  progress_path(kidPf, sizeof kidPf);
  assert(strstr(kidPf, "progress-") != NULL && strcmp(kidPf, mainPf) != 0);

  /* Main's progress must NOT leak into extra profile */
  assert(item_offset(m.id) < 0);

  /* Save extra profile's own progress */
  lib_set_progress(m.id, &m, m.id, 660000.0, 7200000.0, 0);
  store_writes_wait();
  assert(progress_exists(kidPf));

  /* Delete extra profile -> removes progress-<kid>.json and switches back to main */
  assert(profiles_delete(kid));
  store_writes_wait();
  assert(!progress_exists(kidPf));
  assert(!store_person_on());
  assert(fabs(item_offset(m.id) - 120000.0) < 1.0);

  /* Logout removes main's progress.json too */
  sb_forget_local();
  store_writes_wait();
  assert(!progress_exists(mainPf));
  printf("PASS test_profiles_and_logout\n");
}

/* 5. Latest-wins race: older queued async writes NEVER overwrite a newer sync background save */
static void test_latest_wins_race(void) {
  char dir[1024], pgPath[1100];
  next_dir(dir, sizeof dir);
  snprintf(pgPath, sizeof pgPath, "%s/progress.json", dir);

  /* Burst 40 async saves, then immediately issue a final sync save at 999 s. */
  for (int i = 1; i <= 40; i++) {
    progress_save_file(pgPath, "tt7777777", "tt7777777", "movie", "Race", i * 1000.0, 7200000.0, 0, NULL, 0);
  }
  assert(progress_save_file(pgPath, "tt7777777", "tt7777777", "movie", "Race", 999000.0, 7200000.0, 0, NULL, 1));
  /* Wait for the background writer thread to drain every earlier async item. */
  store_writes_wait();

  cJSON *lib = cJSON_CreateObject();
  assert(progress_reconcile_file(pgPath, lib) == 1);
  cJSON *it = cJSON_GetObjectItemCaseSensitive(lib, "tt7777777");
  assert(it != NULL);
  double to = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(it, "state"), "timeOffset")->valuedouble;
  assert(fabs(to - 999000.0) < 1.0);
  cJSON_Delete(lib);
  printf("PASS test_latest_wins_race\n");
}

/* 6. WI-114 utimensat() 1-hour throttle in store.c::cache_read() */
static void test_wi114_utimensat_throttle(void) {
  char dir[1024], base[64], full[1200];
  next_dir(dir, sizeof dir);

  const unsigned char payload[] = "poster-bytes";
  cache_write("poster-throttle-key", payload, sizeof payload - 1);
  store_writes_wait();
  cache_basename("poster-throttle-key", base, sizeof base);
  snprintf(full, sizeof full, "%s/cache/%s", dir, base);

  time_t now = time(NULL);
#ifdef _WIN32
  test_utimensat_reset();
  test_set_fake_atime(full, now - 60); /* 1 minute old -> must NOT touch */
  size_t len = 0;
  unsigned char *b1 = cache_read("poster-throttle-key", 0, &len);
  assert(b1 != NULL && len == sizeof payload - 1);
  free(b1);
  assert(test_utimensat_calls() == 0);

  test_set_fake_atime(full, now - 7200); /* 2 hours old -> MUST touch */
  unsigned char *b2 = cache_read("poster-throttle-key", 0, &len);
  assert(b2 != NULL && len == sizeof payload - 1);
  free(b2);
  assert(test_utimensat_calls() == 1);
#else
  struct timespec recent[2] = { { now - 60, 0 }, { now - 60, 0 } };
  assert(utimensat(AT_FDCWD, full, recent, 0) == 0);
  test_utimensat_reset();

  size_t len = 0;
  unsigned char *b1 = cache_read("poster-throttle-key", 0, &len);
  assert(b1 != NULL && len == sizeof payload - 1);
  free(b1);
  /* Count the app's own utimensat calls (Linux relatime may update atime itself). */
  assert(test_utimensat_calls() == 0);

  struct timespec stale[2] = { { now - 7200, 0 }, { now - 60, 0 } };
  assert(utimensat(AT_FDCWD, full, stale, 0) == 0);
  test_utimensat_reset();
  unsigned char *b2 = cache_read("poster-throttle-key", 0, &len);
  assert(b2 != NULL && len == sizeof payload - 1);
  free(b2);
  /* Stale atime (>= 1 h) MUST call utimensat exactly once. */
  assert(test_utimensat_calls() == 1);
#endif
  printf("PASS test_wi114_utimensat_throttle\n");
}

/* 7. 3a (WI-038 / ResumeGuard): early Back & failed resume jump protection + single retry */
static void test_3a_resume_guard(void) {
  /* Case A: early Back on loading screen and mid-seek */
  ResumeGuard g = { 0 };
  resume_guard_arm(&g, 1800.0);
  assert(!resume_guard_allow_save(&g, 0.0, 0, 0));     /* loading screen (!live): blocked */
  resume_guard_jumped(&g, 10.0);
  assert(!resume_guard_allow_save(&g, 1.0, 1, 1));     /* settling at 1 s: blocked */
  assert(!resume_guard_allow_save(&g, 1800.0, 1, 1));  /* settling even if pos looks right: blocked */
  assert(!resume_guard_allow_save(&g, 5.0, 1, 0));     /* settled at 5 s (jump failed!): blocked */

  /* Case B: failed resume jump retries ONCE after 2.5 s, never twice */
  assert(!resume_guard_should_retry(&g, 2.0, 1, 0, 1, 12.0)); /* only 2.0 s elapsed: wait */
  assert(!resume_guard_should_retry(&g, 2.0, 1, 0, 0, 15.0)); /* paused: don't retry */
  assert(resume_guard_should_retry(&g, 2.0, 1, 0, 1, 12.6));  /* >= 2.5 s & playing & short: RETRY #1 */
  assert(!resume_guard_should_retry(&g, 2.0, 1, 0, 1, 20.0)); /* NEVER retry a second time */
  assert(!resume_guard_allow_save(&g, 3.0, 1, 0));            /* still blocked if retry also failed */

  /* Case C: reaching target (with up to 15 s keyframe snap slack) unlocks saves */
  resume_guard_observe(&g, 1786.0, 1, 0); /* 1800 - 15 = 1785 */
  assert(g.reached == 1);
  assert(resume_guard_allow_save(&g, 1786.0, 1, 0));
  assert(resume_guard_allow_save(&g, 100.0, 1, 1)); /* once reached, later seeks/pauses allowed */

  /* Case D: explicit user seek unlocks saves even if initial resume jump failed */
  ResumeGuard g2 = { 0 };
  resume_guard_arm(&g2, 2400.0);
  resume_guard_jumped(&g2, 1.0);
  assert(!resume_guard_allow_save(&g2, 0.5, 1, 0));
  resume_guard_user_seek(&g2);
  assert(resume_guard_allow_save(&g2, 600.0, 1, 0));
  assert(!resume_guard_should_retry(&g2, 600.0, 1, 0, 1, 10.0)); /* never fights user seek */

  /* Case E: short saved resume (10 s -> threshold 5 s) & "Watch from beginning" (target 0) */
  ResumeGuard g3 = { 0 };
  resume_guard_arm(&g3, 10.0);
  assert(!resume_guard_allow_save(&g3, 0.0, 1, 0));
  assert(!resume_guard_allow_save(&g3, 4.0, 1, 0));
  assert(resume_guard_allow_save(&g3, 5.0, 1, 0));

  ResumeGuard g0 = { 0 };
  assert(resume_guard_allow_save(&g0, 0.0, 1, 0)); /* target 0: allowed */
  printf("PASS test_3a_resume_guard\n");
}

/* 8. 3b (Samsung background save): synchronous save from host thread while main thread is parked */
typedef struct { char file[1200]; int ok; } BgArgs;
static void *host_thread_bg_save(void *ud) {
  BgArgs *a = ud;
  a->ok = progress_save_file(a->file, "tt0133093", "tt0133093", "movie", "Background Test",
                             3125000.0, 8160000.0, 0, NULL, 1);
  return NULL;
}

static void test_3b_background_save_from_host_thread(void) {
  char dir[1024];
  next_dir(dir, sizeof dir);

  /* Film originally saved at 100 s in state.json */
  Item m = make_movie("tt0133093", "Background Test");
  lib_set_progress(m.id, &m, m.id, 100000.0, 8160000.0, 1);
  store_flush_now();

  /* Simulate Tizen host thread calling sb_host_life(0) -> player_bg_save_now() while main thread is parked */
  BgArgs args;
  memset(&args, 0, sizeof args);
  progress_path(args.file, sizeof args.file);
  pthread_t th;
  assert(pthread_create(&th, NULL, host_thread_bg_save, &args) == 0);
  assert(pthread_join(th, NULL) == 0);
  assert(args.ok == 1);

  /* App killed while hidden (no store_flush_now() on main thread!) -> cold restart restores 3125 s */
  progress_reset_cache();
  store_init(dir);
  sb_init();
  assert(fabs(item_offset(m.id) - 3125000.0) < 1.0);
  printf("PASS test_3b_background_save_from_host_thread\n");
}

/* 9. 3c (MarkedGuard): clears P.marked after sustained normal playback well before credits */
static void test_3c_marked_guard(void) {
  double dur = 7200.0; /* 2 h film: credits start at 6840 s (95%), margin 120 s -> wellBefore < 6720 s */
  int marked = 1;
  double acc = 0;

  /* Inside credits (6900 s): stays marked */
  for (int i = 0; i < 400; i++)
    assert(marked_guard_tick(&marked, &acc, 0.5, 1, 0, 6900.0, dur, 0, 0, 0) == 0);
  assert(marked == 1 && acc == 0);

  /* Just before credits inside 2-min margin (6750 s): stays marked */
  for (int i = 0; i < 400; i++)
    assert(marked_guard_tick(&marked, &acc, 0.5, 1, 0, 6750.0, dur, 0, 0, 0) == 0);
  assert(marked == 1 && acc == 0);

  /* Rewind to 3000 s (well before credits), play for 100 s -> still marked, acc == 100 */
  for (int i = 0; i < 200; i++)
    assert(marked_guard_tick(&marked, &acc, 0.5, 1, 0, 3000.0 + i * 0.5, dur, 0, 0, 0) == 0);
  assert(marked == 1 && fabs(acc - 100.0) < 0.01);

  /* Pause for 500 ticks well before credits -> does NOT advance or clear */
  for (int i = 0; i < 500; i++)
    assert(marked_guard_tick(&marked, &acc, 0.5, 0, 0, 3100.0, dur, 0, 0, 0) == 0);
  assert(marked == 1 && fabs(acc - 100.0) < 0.01);

  /* Scrub back into credits -> resets accumulator to 0 */
  assert(marked_guard_tick(&marked, &acc, 0.5, 1, 0, 6850.0, dur, 0, 0, 0) == 0);
  assert(marked == 1 && acc == 0);

  /* Rewind back to 3000 s and play 180 s continuously -> clears on the 360th 0.5 s tick */
  int clearedAt = -1;
  for (int i = 1; i <= 400; i++) {
    if (marked_guard_tick(&marked, &acc, 0.5, 1, 0, 3000.0 + i * 0.5, dur, 0, 0, 0)) {
      clearedAt = i;
      break;
    }
  }
  assert(clearedAt == 360 && marked == 0 && acc == 0);

  /* Custom outro chapter (outroStart = 5000 s): 4950 s is within margin -> stays marked */
  marked = 1; acc = 0;
  for (int i = 0; i < 400; i++)
    assert(marked_guard_tick(&marked, &acc, 0.5, 1, 0, 4950.0, dur, 0, 1, 5000.0) == 0);
  assert(marked == 1);

  /* Short 20-min episode (1200 s): need = min(180, 1200*0.15) = 180 s; 5-min clip (300 s): need = 45 s */
  marked = 1; acc = 0;
  int shortCleared = 0;
  for (int i = 1; i <= 100; i++) {
    if (marked_guard_tick(&marked, &acc, 0.5, 1, 0, 60.0 + i * 0.5, 300.0, 1, 0, 0)) {
      shortCleared = i;
      break;
    }
  }
  assert(shortCleared == 90 && marked == 0);
  printf("PASS test_3c_marked_guard\n");
}

int main(int argc, char **argv) {
  assert(argc >= 2 && argv[1][0]);
  snprintf(baseDir, sizeof baseDir, "%s", argv[1]);
  test_periodic_sidecar_no_state_rewrite();
  test_startup_reconciliation_and_cap();
  test_damaged_progress_files_ignored();
  test_profiles_and_logout();
  test_latest_wins_race();
  test_wi114_utimensat_throttle();
  test_3a_resume_guard();
  test_3b_background_save_from_host_thread();
  test_3c_marked_guard();
  printf("ALL PHASE 2 TESTS PASSED\n");
  return 0;
}
