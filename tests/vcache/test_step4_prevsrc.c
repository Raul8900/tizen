/* Host unit test for Step 4 prevsrc seeding (ps_seed_begin/items/finish)
   with minimal stubs proving: zero sb_streams() calls on reuse, no mutation
   of caller Stream arrays, immediate open_cur() on cached hit, phase=4 on
   complete miss, and clean reset (returns 0 -> defer) on partial miss. */
#include "core/prevsrc.h"
#include "core/best.h"
#include "core/seekprev.h"
#include "core/prevspike.h"
#include "core/app.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static int g_sbStreamsCalls, g_mkvOpenCalls, g_mkvCloseCalls;
static char g_lastOpenUrl[256];
static int g_prevOn = 1;
static double g_now = 100.0;

int prev_enabled(void) { return g_prevOn; }
double app_now(void) { return g_now; }
void sp_verify_reset(void) {}
void sp_source_stop(void) {}
void sp_source_idle(void) {}
int sp_source_on(MkvSession *m) { (void)m; return 0; }
int sp_source_made(void) { return 0; }
void sp_source_start(MkvSession *m, const char *k) { (void)m; (void)k; }
static int g_dummyMkv;
MkvSession *mkv_open_keys(const char *url) {
  g_mkvOpenCalls++;
  snprintf(g_lastOpenUrl, sizeof g_lastOpenUrl, "%s", url ? url : "");
  return (MkvSession *)&g_dummyMkv;
}
void mkv_close(MkvSession *m) { (void)m; g_mkvCloseCalls++; }
int mkv_key_count(MkvSession *m) { (void)m; return 0; }
long mkv_preview_info(MkvSession *m, long long *b) { (void)m; if (b) *b = 0; return 0; }
int mkv_key_time(MkvSession *m, int i, double *t) { (void)m; (void)i; (void)t; return 0; }
int mkv_dead(MkvSession *m) { (void)m; return 0; }
int mkv_state(MkvSession *m) { (void)m; return 0; }
const char *mkv_error(MkvSession *m) { (void)m; return ""; }
unsigned sb_streams(const char *type, const char *vid, int q, StreamPartCb p, StreamDoneCb d, void *ud) {
  (void)type; (void)vid; (void)q; (void)p; (void)d; (void)ud;
  g_sbStreamsCalls++;
  return 1;
}
void sb_streams_cancel(unsigned tok) { (void)tok; }
void best_stream_info(const Stream *s, char *out, size_t cap) {
  snprintf(out, cap, "%s %s %s", s->name, s->title, s->filename);
}
void best_hdr_of(const char *label, char *out, size_t cap) {
  if (strstr(label, "HDR") || strstr(label, "DV")) snprintf(out, cap, "HDR");
  else out[0] = 0;
}
const char *best_res_of(const char *label) {
  if (strstr(label, "2160p")) return "2160p";
  if (strstr(label, "1080p")) return "1080p";
  if (strstr(label, "720p")) return "720p";
  return "";
}
double best_label_mb(const char *label) {
  if (strstr(label, "2.0 GB")) return 2048.0;
  return 0;
}
int best_rate(const Stream *s, const TvCaps *c, double mbps, double durMin, BestRate *out) {
  (void)c; (void)mbps; (void)durMin; (void)out;
  return !s->p2p && strncmp(s->url, "http", 4) == 0;
}

static Stream mk(const char *url, const char *name, const char *title, const char *fn, double size) {
  Stream s;
  memset(&s, 0, sizeof s);
  snprintf(s.url, sizeof s.url, "%s", url);
  snprintf(s.name, sizeof s.name, "%s", name);
  snprintf(s.title, sizeof s.title, "%s", title);
  snprintf(s.filename, sizeof s.filename, "%s", fn);
  s.size = size;
  return s;
}

int main(void) {
  Stream heavy = mk("https://cdn.example/4k.mkv", "4K HDR", "", "film.2160p.mkv", 80e9);
  Stream light1080 = mk("https://cdn.example/1080.mkv", "1080p x264", "2.0 GB", "film.1080p.mkv", 0);
  Stream light720 = mk("https://cdn.example/720.mkv", "720p x264", "1.0 GB", "film.720p.mkv", 1e9);
  Stream hdr1080 = mk("https://cdn.example/hdr.mkv", "1080p HDR", "2.0 GB", "film.hdr.mkv", 2e9);

  /* 1. Partial list with no light candidate -> returns 0 (caller defers ps_want), zero HTTP. */
  Stream onlyHeavy[2] = { heavy, hdr1080 };
  assert(ps_seed_begin("movie", "tt1", "tt1", 120, heavy.url, heavy.size) == 1);
  ps_seed_items(onlyHeavy, 2);
  assert(ps_seed_finish(0) == 0);
  assert(!ps_busy() && g_sbStreamsCalls == 0 && g_mkvOpenCalls == 0);

  /* 2. Complete list with no light candidate -> returns 1 (phase=4, no re-ask), zero HTTP. */
  assert(ps_seed_begin("movie", "tt1", "tt1", 120, heavy.url, heavy.size) == 1);
  ps_seed_items(onlyHeavy, 2);
  assert(ps_seed_finish(1) == 1);
  assert(!ps_busy() && g_sbStreamsCalls == 0 && g_mkvOpenCalls == 0);

  /* 3. Partial list WITH light candidates -> picks 720p over 1080p immediately, zero HTTP,
        and does not mutate caller's Stream.size (stays 0). */
  Stream mix[3] = { heavy, light1080, light720 };
  assert(ps_seed_begin("movie", "tt2", "tt2", 120, heavy.url, heavy.size) == 1);
  ps_seed_items(mix, 3);
  assert(mix[1].size == 0);
  assert(ps_seed_finish(0) == 1);
  assert(ps_busy() && g_sbStreamsCalls == 0 && g_mkvOpenCalls == 1);
  assert(strcmp(g_lastOpenUrl, light720.url) == 0);

  /* 4. Subsequent ps_seed_begin for same active vid is a no-op (keeps active copy). */
  assert(ps_seed_begin("movie", "tt2", "tt2", 120, heavy.url, heavy.size) == 0);
  assert(g_mkvOpenCalls == 1 && g_mkvCloseCalls == 0);

  ps_cancel();
  assert(g_mkvCloseCalls == 1);
  assert(g_sbStreamsCalls == 0);
  puts("passed step 4 prevsrc seeding checks");
  return 0;
}
