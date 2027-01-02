/* Taste: marks, quiet signals, starts, the build on a worker thread, the row (see taste.h) */
#include "core/taste.h"
#include "core/tastegraph.h"
#include "core/tastectx.h"
#include "core/store.h"
#include "core/tmdb.h"
#include "core/net.h"
#include "core/json.h"
#include "core/i18n.h"
#include "core/profiles.h"
#include "core/notify.h"
#include "core/best.h"
#include "core/scrobble.h"
#include "core/trakt.h"
#include "core/app.h"
#include "platform/plat.h"
#include <SDL2/SDL.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>

static unsigned ver = 1;
unsigned taste_version(void) { return ver; }
static double wall(void) { return (double)time(NULL); }
static int today(void) { time_t t = time(NULL); struct tm lt; localtime_r(&t, &lt); return (lt.tm_year + 1900) * 1000 + lt.tm_yday; }
static long day_n(double t) { return (long)((t + 0) / 86400.0); }
static int imdb_id(const char *id) { if (!id || strncmp(id, "tt", 2) || strlen(id) >= 16 || strlen(id) < 7) return 0; for (const char *p = id + 2; *p; p++) if (*p < '0' || *p > '9') return 0; return 1; }
static void show_of(const char *id, char *out, size_t cap) { snprintf(out, cap, "%s", id ? id : ""); char *c = strchr(out, ':'); if (c) *c = 0; } /* an episode's show */

/* ---- marks ---- */
static const cJSON *marks(void) { return store_node("tasteMarks"); }
int taste_mark(const char *id) { if (!SB_TASTE_MARKS || !id) return 0; char s[24]; show_of(id, s, sizeof s); const cJSON *o = cJSON_GetObjectItemCaseSensitive(marks(), s); int m = (int)js_num(o, "m", 0); return m >= 1 && m <= 3 ? m : 0; }
static int rebuildSoon;
void taste_set_mark(const char *id, const char *type, int m) {
  if (!SB_TASTE_MARKS || !id || !*id) return; char s[24]; show_of(id, s, sizeof s); if (strlen(s) >= 20) return;
  const cJSON *cur = marks(); cJSON *n = cJSON_IsObject(cur) ? cJSON_Duplicate(cur, 1) : cJSON_CreateObject();
  cJSON_DeleteItemFromObjectCaseSensitive(n, s);
  if (m >= 1 && m <= 3) { cJSON *o = cJSON_CreateObject(); cJSON_AddNumberToObject(o, "m", m); cJSON_AddStringToObject(o, "ty", type && !strcmp(type, "series") ? "series" : "movie"); cJSON_AddNumberToObject(o, "t", wall()); cJSON_AddItemToObject(n, s, o); }
  while (cJSON_GetArraySize(n) > 2000) { cJSON *old = NULL, *e; cJSON_ArrayForEach(e, n) if (!old || js_num(e, "t", 0) < js_num(old, "t", 0)) old = e; cJSON_Delete(cJSON_DetachItemViaPointer(n, old)); }
  store_set_node("tasteMarks", n); ver++; rebuildSoon = 1; fprintf(stderr, "[taste] a mark %s (%d kept)\n", m ? "set" : "taken away", cJSON_GetArraySize(n)); }
int taste_next_mark(int m) { return m == TASTE_NONE ? TASTE_LOVE : m == TASTE_LOVE ? TASTE_LIKE : m == TASTE_LIKE ? TASTE_NO : TASTE_NONE; }
const char *taste_mark_icon(int m) { return m == TASTE_LOVE ? "tm_love" : m == TASTE_LIKE ? "tm_like" : m == TASTE_NO ? "tm_no" : "tm_none"; }
const char *taste_mark_name(int m) { return T(m == TASTE_LOVE ? "Love" : m == TASTE_LIKE ? "Like" : m == TASTE_NO ? "Not for me" : "Rate"); }
int taste_hidden(const char *id) { return taste_mark(id) == TASTE_NO; }
int taste_hide_list(ItemList *l) {
  if (!SB_TASTE_MARKS || !l || !l->n || !cJSON_GetArraySize(marks())) return 0; int k = 0, out = 0;
  for (int i = 0; i < l->n; i++) { if (taste_hidden(l->items[i].id)) { out++; continue; } if (k != i) l->items[k] = l->items[i]; k++; } l->n = k; return out; }

/* ---- quiet signals ---- */
void taste_quiet(const char *id, const char *type, int kind) {
  if (!id || !imdb_id(id)) return; static const float D[] = { 0.4f, -0.15f, 0.12f, -0.6f }; if (kind < 0 || kind > 3) return;
  const cJSON *cur = store_node("tasteQuiet"); cJSON *n = cJSON_IsObject(cur) ? cJSON_Duplicate(cur, 1) : cJSON_CreateObject();
  cJSON *e = cJSON_GetObjectItemCaseSensitive(n, id); float s = cJSON_IsArray(e) ? (float)cJSON_GetArrayItem(e, 0)->valuedouble : 0; s += D[kind]; if (s > 1) s = 1; if (s < -1) s = -1;
  cJSON_DeleteItemFromObjectCaseSensitive(n, id); cJSON *a = cJSON_CreateArray(); cJSON_AddItemToArray(a, cJSON_CreateNumber(roundf(s * 100) / 100)); cJSON_AddItemToArray(a, cJSON_CreateNumber(wall())); cJSON_AddItemToArray(a, cJSON_CreateString(type && !strcmp(type, "series") ? "s" : "m")); cJSON_AddItemToObject(n, id, a);
  while (cJSON_GetArraySize(n) > 300) { cJSON *old = NULL, *x; cJSON_ArrayForEach(x, n) if (!old || cJSON_GetArrayItem(x, 1)->valuedouble < cJSON_GetArrayItem(old, 1)->valuedouble) old = x; cJSON_Delete(cJSON_DetachItemViaPointer(n, old)); }
  store_set_node("tasteQuiet", n); }

/* ---- starts and their context ---- */
static int dev_kind(void) {
#if defined(SB_PHONE) || defined(SB_IOS)
  return 1;
#elif defined(SB_MAC) || defined(SB_WIN)
  return 2;
#else
  return 0;
#endif
}
static double lastAct;
/* what came just before (this device): {"t": ended at, "e": 1 film finished, 2 episode finished, 3 dropped, "s": the show, "n": its episodes this sitting, "sd": a series' last episode watched at, "ft": a film finished at} */
static void ctx_now(TcCtx *c, double now) {
  memset(c, 0, sizeof *c); time_t t = (time_t)now; struct tm lt; localtime_r(&t, &lt); c->hour = lt.tm_hour; c->wday = lt.tm_wday; c->dev = dev_kind(); c->gapH = 999; c->seriesDoneDays = 999;
  const cJSON *L = store_node("tasteLast"); double te = js_num(L, "t", 0);
  if (te > 0) { c->gapH = (float)((now - te) / 3600.0); if (c->gapH < 3) { c->prevEnd = (int)js_num(L, "e", 0); c->sitting = (int)js_num(L, "n", 0); } }
  double sd = js_num(L, "sd", 0); if (sd > 0) c->seriesDoneDays = (float)((now - sd) / 86400.0);
  if (te > 0 && now - te < 86400.0) c->prevKind = js_str(L, "s", "")[0] ? 1 : 2;
  double ft = js_num(L, "ft", 0); c->filmTonight = ft > 0 && now - ft < 6 * 3600.0 && lt.tm_hour >= 17;
  c->multi = 0; c->family = 0;
  { ItemList cw; if (lib_cw_items(&cw) > 0) { for (int i = 0; i < cw.n; i++) { if (!strcmp(cw.items[i].type, "series")) c->showOn = 1; if (cw.items[i].newEp > 0) c->newEp = 1; } } itemlist_clear(&cw); }
  c->browseMin = (float)((app_now() - lastAct) / 60.0); } /* (browsing: since the app came up or the last film) */
static const cJSON *starts(void) { return store_node("tasteStarts"); }
static int starts_load(TcStart *out, int max) {
  int n = 0; const cJSON *e; cJSON_ArrayForEach(e, starts()) { if (n >= max || !cJSON_IsArray(e) || cJSON_GetArraySize(e) < 14) continue; TcStart *s = &out[n++]; memset(s, 0, sizeof *s);
    #define AI(i) (cJSON_GetArrayItem(e, i)->valuedouble)
    s->t = atof(e->string); snprintf(s->id, sizeof s->id, "%s", cJSON_IsString(cJSON_GetArrayItem(e, 0)) ? cJSON_GetArrayItem(e, 0)->valuestring : ""); s->label = (int)AI(2);
    s->c.hour = (int)AI(3); s->c.wday = (int)AI(4); s->c.dev = (int)AI(5); s->c.gapH = (float)AI(6); s->c.prevEnd = (int)AI(7); s->c.sitting = (int)AI(8); s->c.multi = (int)AI(9); s->c.newEp = (int)AI(10); s->c.showOn = (int)AI(11); s->genre = (int)AI(12); if (cJSON_GetArraySize(e) >= 15) s->c.prevKind = (int)AI(14);
    #undef AI
  }
  for (int i = 1; i < n; i++) { TcStart v = out[i]; int k = i - 1; while (k >= 0 && out[k].t > v.t) { out[k + 1] = out[k]; k--; } out[k + 1] = v; } return n; }
/* the facts of a title the graph knows (kind, length, genres): the pool's, kept by the main thread */
typedef struct { char imdb[16], ty; int code; char name[160], poster[64], back[64]; char *ov; float vote, score; int votes, year, runtime, ng; unsigned short gen[6]; char lang[4]; int src; unsigned md; } Pick; /* src: 0 For you, 1-2 Because, 3 gems, 4 new; md: its moods (1 << TMD_*) */
static int chosenMood = -1, moodFromMore = -1, timeMoment = TM_UNWIND; /* (the pill taken, TMD_*, -1 For you: kept for the visit, a profile's switch clears it; a mood taken from More stays in the line; the time's moment, unseen) */
static Pick *pool; static int npool; static int poolCold, poolBaseline, poolQuick; static double poolAt; static char poolFor[16]; /* (poolQuick: a first pool made at once, the full build still to come) */
static const Pick *pool_find(const char *imdb) { for (int i = 0; i < npool; i++) if (!strcmp(pool[i].imdb, imdb)) return &pool[i]; return NULL; }
void taste_started(const char *type, const char *id, const char *vid, int runtimeMin) {
  if (!id || !*id) return; lastAct = app_now(); char sid[24]; show_of(id, sid, sizeof sid); double now = wall(); TcCtx c; ctx_now(&c, now);
  int series = type && !strcmp(type, "series"); const cJSON *L = store_node("tasteLast"); int continued = 0, firstEp = 0;
  if (series) { cJSON *lit = lib_get(sid); const cJSON *st = js_obj(lit, "state"); double ow = js_num(st, "overallTimeWatched", 0); continued = ow > 20 * 60000.0 || !strcmp(js_str(L, "s", ""), sid); const char *v = vid ? strchr(vid, ':') : NULL; firstEp = !continued && v && !strcmp(v, ":1:1"); }
  cJSON *lit = lib_get(sid); int rewatch = !series && js_num(js_obj(lit, "state"), "timesWatched", 0) >= 1;
  const Pick *pk = pool_find(sid); int fam = 0, gen = 0; if (pk) { gen = pk->ng ? pk->gen[0] : 0; for (int q = 0; q < pk->ng; q++) fam |= pk->gen[q] == 10751 || pk->gen[q] == 16 || pk->gen[q] == 10762; if (!runtimeMin) runtimeMin = pk->runtime; }
  int label = tc_label(series, runtimeMin, continued, firstEp, rewatch, fam);
  const cJSON *cur = starts(); cJSON *n = cJSON_IsObject(cur) ? cJSON_Duplicate(cur, 1) : cJSON_CreateObject(); char k[24]; snprintf(k, sizeof k, "%.0f", now);
  cJSON *a = cJSON_CreateArray(); cJSON_AddItemToArray(a, cJSON_CreateString(sid)); cJSON_AddItemToArray(a, cJSON_CreateString(series ? "s" : "m")); double v[] = { label, c.hour, c.wday, c.dev, roundf(fminf(c.gapH, 999) * 10) / 10, c.prevEnd, c.sitting, c.multi, c.newEp, c.showOn, gen, runtimeMin, c.prevKind };
  for (unsigned i = 0; i < sizeof v / sizeof *v; i++) cJSON_AddItemToArray(a, cJSON_CreateNumber(v[i])); cJSON_DeleteItemFromObjectCaseSensitive(n, k); cJSON_AddItemToObject(n, k, a);
  while (cJSON_GetArraySize(n) > 400) cJSON_DeleteItemFromObject(n, n->child->string); /* (the oldest first: keys are times, added in order) */
  store_set_node("tasteStarts", n);
  /* a pick started: the fallback's clock starts again */
  if (pk) { cJSON *f = cJSON_IsObject(store_node("tasteFall")) ? cJSON_Duplicate(store_node("tasteFall"), 1) : cJSON_CreateObject(); cJSON_DeleteItemFromObjectCaseSensitive(f, "st"); cJSON_AddNumberToObject(f, "st", now); store_set_node("tasteFall", f); }
  fprintf(stderr, "[taste] a start kept (moment %d, %d kept)\n", label, cJSON_GetArraySize(n)); }
void taste_ended(const char *type, const char *id, const char *vid, double minutes, int finished) {
  if (!id || !*id) return; lastAct = app_now(); char sid[24]; show_of(id, sid, sizeof sid); int series = type && !strcmp(type, "series"); double now = wall();
  const cJSON *cur = store_node("tasteLast"); cJSON *n = cJSON_IsObject(cur) ? cJSON_Duplicate(cur, 1) : cJSON_CreateObject();
  int same = !strcmp(js_str(cur, "s", ""), sid) && now - js_num(cur, "t", 0) < 3 * 3600.0; int eps = series ? (same ? (int)js_num(cur, "n", 0) : 0) + (minutes >= 10 ? 1 : 0) : 0;
  #define PUT(k, v) do { cJSON_DeleteItemFromObjectCaseSensitive(n, k); cJSON_AddNumberToObject(n, k, v); } while (0)
  PUT("t", now); PUT("e", finished ? (series ? 2 : 1) : (minutes >= 10 ? 0 : 3)); PUT("n", eps); cJSON_DeleteItemFromObjectCaseSensitive(n, "s"); cJSON_AddStringToObject(n, "s", series ? sid : "");
  if (!series && finished) PUT("ft", now);
  if (series && finished && vid) { cJSON *lit = lib_get(sid); if (lit && lib_series_watched(lit, js_arr(sb_meta_cached("series", sid), "videos"))) PUT("sd", now); } /* (the series' last episode: a new series may be next) */
  #undef PUT
  store_set_node("tasteLast", n);
  if (!series && !finished && minutes > 0.5 && minutes < 10) taste_quiet(sid, type, TQ_ABANDON); }
int taste_end_offer(const char *type, const char *id, int lastOfSeason) {
  if (!SB_TASTE_MARKS || !id) return 0; char sid[24]; show_of(id, sid, sizeof sid); if (!imdb_id(sid) || taste_mark(sid)) return 0; if (type && !strcmp(type, "series") && !lastOfSeason) return 0;
  const char *had = store_get("tasteOffered", ""); if (strstr(had, sid)) return 0;
  static char b[4096]; snprintf(b, sizeof b, "%s %s", sid, had); b[3000] = 0; char *sp = strrchr(b, ' '); if (strlen(b) >= 3000 && sp) *sp = 0; store_set("tasteOffered", b); return 1; }

/* ---- the device's budgets, read at run time (the weakest first) ---- */
static int tier(void) { int mb = plat_mem_total_mb(); return mb <= 0 || mb <= 1600 ? 0 : mb <= 3200 ? 1 : 2; }

/* ---- the build: a snapshot of this profile on the main thread, the work on a worker ---- */
typedef struct { TgInput in; TasteSeed *seeds, *quiet; char (*excl)[16]; char pid[16]; int baseline, quick; unsigned libv; TgOut out; Pick *picks; int npicks; TasteStats st; int ok; char xid[60][16]; int xcode[60], nx, xwait; double xAt; } Job;
static Job *job; static pthread_t th; static volatile int jobDone, stopNow, running;
static double buildAfter; static int buildDay;
static float lib_signal(const cJSON *l, double *t) {
  const cJSON *s = js_obj(l, "state"); const char *ty = js_str(l, "type", ""); double ow = js_num(s, "overallTimeWatched", 0), du = js_num(s, "duration", 0), tw = js_num(s, "timesWatched", 0), fw = js_num(s, "flaggedWatched", 0);
  const char *lw = js_str(s, "lastWatched", ""); struct tm tm0; memset(&tm0, 0, sizeof tm0); *t = 0; if (sscanf(lw, "%d-%d-%dT%d:%d", &tm0.tm_year, &tm0.tm_mon, &tm0.tm_mday, &tm0.tm_hour, &tm0.tm_min) >= 3) { tm0.tm_year -= 1900; tm0.tm_mon--; *t = (double)timegm(&tm0); }
  if (ow < 5 * 60000.0 && !tw && !fw) return 0; double idle = wall() - *t;
  if (!strcmp(ty, "movie")) { int fin = tw > 0 || fw > 0 || (du > 0 && ow >= 0.9 * du); if (tw >= 2) return 4; if (fin) return 1; if (idle > 14 * 86400.0 && du > 0 && ow < 0.2 * du) return -1; return 0.5f; }
  if (ow >= 90 * 60000.0 || fw > 0) return 1; if (idle > 14 * 86400.0 && ow < 60 * 60000.0) return -1; return 0.5f; }
static void lang2(const char *v, char *out) { /* a language setting as ISO 639-1 */
  static const char *const M[][2] = { { "eng", "en" }, { "fre", "fr" }, { "fra", "fr" }, { "ger", "de" }, { "deu", "de" }, { "spa", "es" }, { "ita", "it" }, { "por", "pt" }, { "ara", "ar" }, { "rus", "ru" }, { "tur", "tr" }, { "dut", "nl" }, { "nld", "nl" }, { "pol", "pl" },
    { "swe", "sv" }, { "dan", "da" }, { "nor", "no" }, { "fin", "fi" }, { "gre", "el" }, { "ell", "el" }, { "hun", "hu" }, { "cze", "cs" }, { "ces", "cs" }, { "rum", "ro" }, { "ron", "ro" }, { "bul", "bg" }, { "hrv", "hr" }, { "srp", "sr" }, { "ukr", "uk" }, { "vie", "vi" },
    { "ind", "id" }, { "per", "fa" }, { "fas", "fa" }, { "slo", "sk" }, { "slk", "sk" }, { "jpn", "ja" }, { "kor", "ko" }, { "chi", "zh" }, { "zho", "zh" }, { "hin", "hi" }, { NULL, NULL } };
  out[0] = 0; if (!v || !*v) return; char l[8]; int n = 0; for (; v[n] && n < 7 && v[n] != '-' && v[n] != '_'; n++) l[n] = (char)(v[n] | 32); l[n] = 0;
  if (n == 2) { snprintf(out, 4, "%s", l); return; } for (int i = 0; M[i][0]; i++) if (!strcmp(M[i][0], l)) { snprintf(out, 4, "%s", M[i][1]); return; } }
static int excl_add(char (*ex)[16], int n, int max, const char *id) { if (n >= max || !imdb_id(id)) return n; snprintf(ex[n], 16, "%s", id); return n + 1; }
static Job *snapshot(void) {
  Job *j = calloc(1, sizeof *j); if (!j) return NULL; int T0 = tier(); j->st.tier = T0; snprintf(j->pid, sizeof j->pid, "%s", profiles_active());
  int maxS = 2600, nseed = 0, nex = 0; j->seeds = calloc(maxS, sizeof(TasteSeed)); j->excl = calloc(maxS, 16); j->quiet = calloc(320, sizeof(TasteSeed));
  /* the library: what was watched, how far, how often (each title its signal), and everything in it is never picked */
  cJSON *lib = store_node("lib"); const cJSON *l;
  cJSON_ArrayForEach(l, lib) { const char *id = js_str(l, "_id", l->string), *ty = js_str(l, "type", ""); if (!imdb_id(id) || (strcmp(ty, "movie") && strcmp(ty, "series"))) continue;
    double t; float w = lib_signal(l, &t); int inLib = !js_bool(l, "removed", 0) && !js_bool(l, "temp", 0); if (w || inLib) nex = excl_add(j->excl, nex, maxS, id);
    if (w && nseed < maxS) { TasteSeed *s = &j->seeds[nseed++]; snprintf(s->id, 16, "%s", id); s->ty = ty[0] == 's' ? 's' : 'm'; s->w = w; s->t = t; } }
  /* the marks: Love +6, Like +3, Not for me -3, on top of what the library says */
  const cJSON *m; cJSON_ArrayForEach(m, marks()) { if (!m->string || !imdb_id(m->string)) continue; int mk = (int)js_num(m, "m", 0); float w = mk == 3 ? 6 : mk == 2 ? 3 : mk == 1 ? -3 : 0; if (!w) continue;
    int k = 0; while (k < nseed && strcmp(j->seeds[k].id, m->string)) k++;
    if (k == nseed) { if (nseed >= maxS) continue; nseed++; snprintf(j->seeds[k].id, 16, "%s", m->string); j->seeds[k].ty = js_str(m, "ty", "movie")[0] == 's' ? 's' : 'm'; j->seeds[k].w = 0; j->seeds[k].t = js_num(m, "t", 0); }
    if (mk == 1) j->seeds[k].w = -3; else j->seeds[k].w = fmaxf(j->seeds[k].w, 0) + w; if (js_num(m, "t", 0) > j->seeds[k].t) j->seeds[k].t = js_num(m, "t", 0);
    if (mk == 1) nex = excl_add(j->excl, nex, maxS, m->string); }
  /* the quiet signals; resting picks; the in-progress count only while there are few positive titles */
  int npos = 0; for (int i = 0; i < nseed; i++) npos += j->seeds[i].w >= 1; if (npos >= 3) for (int i = 0; i < nseed; i++) if (j->seeds[i].w > 0 && j->seeds[i].w < 1) j->seeds[i].w = 0;
  int nq = 0; const cJSON *q; cJSON_ArrayForEach(q, store_node("tasteQuiet")) { if (nq >= 320 || !cJSON_IsArray(q)) continue; TasteSeed *s = &j->quiet[nq++]; snprintf(s->id, 16, "%s", q->string); s->w = (float)cJSON_GetArrayItem(q, 0)->valuedouble; s->t = cJSON_GetArrayItem(q, 1)->valuedouble; }
  const cJSON *r; double now = wall(); cJSON_ArrayForEach(r, store_node("tasteRest")) if (js_num(r, "z", 0) > now) nex = excl_add(j->excl, nex, maxS, r->string);
  TgInput *in = &j->in; in->seeds = j->seeds; in->nseeds = nseed; in->excl = (const char (*)[16])j->excl; in->nexcl = nex; in->quiet = j->quiet; in->nquiet = nq; in->now = now;
  lang2(store_get("defaultAudioTrack", ""), in->langs[0]); lang2(store_get("subsLang", ""), in->langs[1]); lang2(i18n_lang(), in->langs[2]); in->nlangs = 3;
  { time_t t = (time_t)now; struct tm lt; localtime_r(&t, &lt); in->month = lt.tm_mon + 1; in->mday = lt.tm_mday; }
  { static TcStart st[400]; int n = starts_load(st, 400); TcCtx c; ctx_now(&c, now); float sum = 0; int k = 0; const cJSON *ss = starts(); (void)ss;
    for (const cJSON *e = starts() ? starts()->child : NULL; e; e = e->next) { if (cJSON_GetArraySize(e) < 14) continue; int h = (int)cJSON_GetArrayItem(e, 3)->valuedouble, rt = (int)cJSON_GetArrayItem(e, 13)->valuedouble; if (rt > 0 && abs(h - c.hour) <= 1) { sum += rt; k++; } }
    in->prefMin = k >= 3 ? sum / k : 0; (void)n; }
  static const int S[3] = { 10, 20, 20 }, R[3] = { 40, 100, 100 }, F[3] = { 500, 1000, 1500 }, A[3] = { 1, 2, 2 };
  in->seedsMax = S[T0]; in->rerank = R[T0]; in->factsMax = F[T0]; in->atOnce = A[T0]; in->extras = 1;
  /* the fallback: picks shown on five days or more over two weeks and none of them started: the simpler ordering */
  { const cJSON *f = store_node("tasteFall"); double st0 = js_num(f, "st", 0), first = js_num(f, "f", 0); int days = (int)js_num(f, "d", 0);
    j->baseline = SB_TASTE_FALLBACK && first > 0 && now - first > 14 * 86400.0 && now - st0 > 14 * 86400.0 && days >= 5; }
  j->st.seeds = nseed; j->libv = lib_version(); return j; }

/* the worker: TMDB through the app's key (never on the drawing thread), a gap between requests on the weakest TV */
typedef struct { int gapMs; volatile int *stop; int n; } FetchCtx;
static pthread_mutex_t gmu = PTHREAD_MUTEX_INITIALIZER;
static cJSON *fetch(const char *path, void *ud) {
  FetchCtx *f = ud; while (__atomic_load_n(&running, __ATOMIC_ACQUIRE) == 2 && !*f->stop) SDL_Delay(200); /* (a film started: the build waits) */ if (*f->stop) return NULL;
  char url[2048], hdr[480]; if (!tmdb_call_any(path, url, sizeof url, hdr, sizeof hdr)) return NULL;
  for (int tries = 0; tries < 2; tries++) { size_t len = 0; int st = 0; unsigned char *b = net_fetch_sync_hdr(url, hdr[0] ? hdr : NULL, &len, &st, 15000); __sync_add_and_fetch(&f->n, 1);
    if (st == 200 && b) { cJSON *j = cJSON_Parse((const char *)b); free(b); if (f->gapMs) SDL_Delay((Uint32)f->gapMs); return j; }
    free(b); if (st == 429) { SDL_Delay(3000); continue; } break; } /* (TMDB's rate: wait, once) */
  return NULL; }
static cJSON *fetch_none(const char *path, void *ud) { (void)path; (void)ud; return NULL; } /* (a first pool from the kept graph alone: no network) */
static const char *graph_key(void) { return "taste:graph:v2"; }
static void pool_key(const char *pid, char *out, size_t cap) { snprintf(out, cap, "taste:pool:v2:%s", pid); }
static int *awW, *awN, nawW, nawN; static pthread_once_t awOnce = PTHREAD_ONCE_INIT;
static int icmp(const void *a, const void *b) { int x = *(const int *)a, y = *(const int *)b; return x < y ? -1 : x > y; }
static void awards_load_once(void) { /* assets/awards.json (tools/gen-awards.py): once, thread-safe */
  char p[1200]; snprintf(p, sizeof p, "%s/awards.json", plat_asset_dir()); FILE *f = fopen(p, "rb"); if (!f) return;
  fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET); if (n <= 0) { fclose(f); return; }
  char *b = malloc((size_t)n + 1); if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(b); return; } fclose(f); b[n] = 0; cJSON *j = cJSON_Parse(b); free(b); if (!j) return;
  for (int L = 0; L < 2; L++) { const cJSON *a = cJSON_GetObjectItemCaseSensitive(j, L ? "n" : "w"), *e; int c = cJSON_GetArraySize(a), k = 0; int *v = malloc(sizeof(int) * (size_t)(c + 1)); if (!v) continue;
    cJSON_ArrayForEach(e, a) if (cJSON_IsString(e) && !strncmp(e->valuestring, "tt", 2)) v[k++] = atoi(e->valuestring + 2); qsort(v, (size_t)k, sizeof(int), icmp); if (L) { awN = v; nawN = k; } else { awW = v; nawW = k; } }
  cJSON_Delete(j); }
static void awards_load(void) { pthread_once(&awOnce, awards_load_once); }
/* a title's moods, from its genres (TMDB's films' and series' ids), keywords, length, rating and awards */
static int has_g(const unsigned short *g, int n, int x) { for (int i = 0; i < n; i++) if (g[i] == x) return 1; return 0; }
static int aw_has(const int *v, int n, int x) { int lo = 0, hi = n - 1; while (lo <= hi) { int m = (lo + hi) / 2; if (v[m] == x) return 1; if (v[m] < x) lo = m + 1; else hi = m - 1; } return 0; }
static unsigned mood_bits(char ty, const unsigned short *gen, int ng, int runtime, float vote, const int *kw, int nkw, const char *imdb) {
  #define G(x) has_g(gen, ng, x)
  int series = ty == 's', kids = G(10751) || G(10762), anim = G(16), funny = G(35), horror = G(27), thr = G(53), crime = G(80), myst = G(9648), war = G(10752) || G(10768), drama = G(18), doc = G(99);
  int sci = G(878) || G(10765), act = G(28) || G(10759), rom = G(10749), adv = G(12) || G(14) || G(10759) || G(10765), hist = G(36) || G(37) || war, light = funny || kids || G(10402) || rom || anim || G(12);
  int truek = 0; for (int k = 0; k < nkw; k++) truek |= kw[k] == 9672 || kw[k] == 5565; /* (based on a true story, biography) */
  unsigned m = 1u << TMD_SURPRISE;
  if (funny && !horror && !doc) m |= 1u << TMD_FUNNY;
  if ((thr || myst || (crime && act)) && !funny && !kids && !anim) m |= 1u << TMD_THRILL;
  if (light && !horror && !thr && !crime && !war && !doc && vote >= 6.5f) m |= 1u << TMD_FEELGOOD;
  if ((crime || horror || war || (thr && drama)) && !funny && !kids && !anim) m |= 1u << TMD_DARK;
  if ((myst || sci) && (thr || drama || myst) && !kids && !funny && !anim) m |= 1u << TMD_MIND;
  if (rom) m |= 1u << TMD_ROMANCE;
  if (horror) m |= 1u << TMD_SCARY;
  if (truek || doc || G(36)) m |= 1u << TMD_TRUE;
  if ((adv || hist) && vote >= 7 && (series || runtime >= 125)) m |= 1u << TMD_EPIC;
  if (act) m |= 1u << TMD_ACTION;
  if (drama && !horror && !thr && !crime && !myst && !war && vote >= 7) m |= 1u << TMD_HEART;
  if (crime) m |= 1u << TMD_CRIME;
  if (sci) m |= 1u << TMD_SCIFI;
  if (anim) m |= 1u << TMD_ANIM;
  if (kids && !horror) m |= 1u << TMD_FAMILY;
  if (imdb && !strncmp(imdb, "tt", 2) && (aw_has(awW, nawW, atoi(imdb + 2)) || aw_has(awN, nawN, atoi(imdb + 2)))) m |= 1u << TMD_AWARD;
  #undef G
  return m; }
static void *worker(void *arg) {
  plat_thread_background(15); Job *j = arg; awards_load(); j->in.awW = awW; j->in.nawW = nawW; j->in.awN = awN; j->in.nawN = nawN; Uint32 t0 = SDL_GetTicks(); TgGraph g; tg_init(&g);
  if (!getenv("SB_TASTE_NOGRAPH")) { pthread_mutex_lock(&gmu); size_t n = 0; unsigned char *b = cache_read(graph_key(), 180 * 86400L, &n); if (b) { cJSON *x = cJSON_Parse((const char *)b); free(b); if (x) { tg_load(&g, x); cJSON_Delete(x); } } pthread_mutex_unlock(&gmu); } /* (development: SB_TASTE_NOGRAPH, as a new device) */
  FetchCtx fc = { j->quick ? 0 : j->st.tier == 0 ? 150 : 40, &stopNow, 0 }; /* (the first picks: no gap, once) */ int known = g.nn; TgFetch f = j->quick == 1 ? fetch_none : fetch;
  int ok = j->baseline ? tg_build_baseline(&g, &j->in, f, &fc, &j->out, &stopNow) : tg_build(&g, &j->in, f, &fc, &j->out, &stopNow);
  /* the picks with their facts, for the main thread (it never touches the graph) */
  int cap = j->out.n; for (int L = 0; L < 4; L++) cap += j->out.nl[L]; j->picks = calloc((size_t)cap + 1, sizeof(Pick)); int n = 0;
  for (int L = -1; L < 4; L++) { int cnt = L < 0 ? j->out.n : j->out.nl[L]; for (int i = 0; i < cnt; i++) { const TgPick *p = L < 0 ? &j->out.p[i] : &j->out.lst[L][i]; TgNode *x = tg_get(&g, p->code); if (!x || !x->imdb[0]) continue;
      int dup = 0; for (int k = 0; k < n && !dup; k++) dup = !strcmp(j->picks[k].imdb, x->imdb); if (dup) continue; Pick *q = &j->picks[n++];
      snprintf(q->imdb, sizeof q->imdb, "%s", x->imdb); q->ty = (x->code & 1) ? 's' : 'm'; q->code = x->code; snprintf(q->name, sizeof q->name, "%s", x->name ? x->name : ""); snprintf(q->poster, sizeof q->poster, "%s", x->poster ? x->poster : ""); snprintf(q->back, sizeof q->back, "%s", x->back ? x->back : "");
      q->ov = x->ov ? strdup(x->ov) : NULL; q->vote = x->vote; q->votes = x->votes; q->year = x->year; q->runtime = x->runtime; q->ng = x->ng; memcpy(q->gen, x->gen, sizeof q->gen); snprintf(q->lang, sizeof q->lang, "%s", x->lang); q->src = L + 1; q->score = p->score; q->md = mood_bits(q->ty, x->gen, x->ng, x->runtime, x->vote, x->kw, x->nkw, x->imdb); } }
  j->npicks = n; j->ok = ok && n > 0;
  if (fc.n || g.nn != known) { pthread_mutex_lock(&gmu); cJSON *sv = tg_save(&g, j->in.factsMax); char *t = cJSON_PrintUnformatted(sv); cJSON_Delete(sv); if (t) { cache_write(graph_key(), (const unsigned char *)t, strlen(t)); free(t); } pthread_mutex_unlock(&gmu); } /* (nothing new learnt: the kept graph as it is) */
  j->st.requests = fc.n; j->st.nodes = g.nn; j->st.picks = n; j->st.seconds = (SDL_GetTicks() - t0) / 1000.0; j->st.baseline = j->baseline; tg_free(&g);
  __sync_synchronize(); jobDone = 1; return NULL; }
static TasteStats last;
void taste_stats(TasteStats *s) { *s = last; }

/* ---- the pool: kept per profile a day (it is cheap to make again) ---- */
static void pool_free(void) { for (int i = 0; i < npool; i++) free(pool[i].ov); free(pool); pool = NULL; npool = 0; }
static void pool_save(void) {
  cJSON *j = cJSON_CreateObject(); cJSON_AddNumberToObject(j, "at", poolAt); cJSON_AddNumberToObject(j, "cold", poolCold); cJSON_AddNumberToObject(j, "base", poolBaseline); cJSON_AddNumberToObject(j, "q", poolQuick); cJSON *a = cJSON_AddArrayToObject(j, "p");
  for (int i = 0; i < npool; i++) { const Pick *p = &pool[i]; cJSON *o = cJSON_CreateArray(); cJSON_AddItemToArray(o, cJSON_CreateString(p->imdb)); cJSON_AddItemToArray(o, cJSON_CreateString(p->ty == 's' ? "s" : "m")); cJSON_AddItemToArray(o, cJSON_CreateString(p->name));
    cJSON_AddItemToArray(o, cJSON_CreateString(p->poster)); cJSON_AddItemToArray(o, cJSON_CreateString(p->back)); cJSON_AddItemToArray(o, cJSON_CreateString(p->ov ? p->ov : "")); double v[] = { p->vote, p->votes, p->year, p->runtime, p->src, p->score, p->code };
    for (unsigned k = 0; k < sizeof v / sizeof *v; k++) cJSON_AddItemToArray(o, cJSON_CreateNumber(v[k])); cJSON *gg = cJSON_CreateArray(); for (int k = 0; k < p->ng; k++) cJSON_AddItemToArray(gg, cJSON_CreateNumber(p->gen[k])); cJSON_AddItemToArray(o, gg); cJSON_AddItemToArray(o, cJSON_CreateString(p->lang)); cJSON_AddItemToArray(o, cJSON_CreateNumber(p->md)); cJSON_AddItemToArray(a, o); }
  char k[64]; pool_key(poolFor, k, sizeof k); char *t = cJSON_PrintUnformatted(j); cJSON_Delete(j); if (t) { cache_write(k, (const unsigned char *)t, strlen(t)); free(t); } }
static void pool_load(void) {
  pool_free(); poolQuick = 0; snprintf(poolFor, sizeof poolFor, "%s", profiles_active()); char k[64]; pool_key(poolFor, k, sizeof k); size_t n = 0; unsigned char *b = cache_read(k, 3 * 86400L, &n); if (!b) return;
  cJSON *j = cJSON_Parse((const char *)b); free(b); if (!j) return; poolAt = js_num(j, "at", 0); poolCold = (int)js_num(j, "cold", 0); poolBaseline = (int)js_num(j, "base", 0); poolQuick = (int)js_num(j, "q", 0); const cJSON *a = js_arr(j, "p"), *o; int c = cJSON_GetArraySize(a);
  pool = calloc((size_t)c + 1, sizeof(Pick)); cJSON_ArrayForEach(o, a) { if (cJSON_GetArraySize(o) < 15) continue; Pick *p = &pool[npool++];
    #define S(i) (cJSON_IsString(cJSON_GetArrayItem(o, i)) ? cJSON_GetArrayItem(o, i)->valuestring : "")
    #define N(i) (cJSON_GetArrayItem(o, i)->valuedouble)
    snprintf(p->imdb, sizeof p->imdb, "%s", S(0)); p->ty = S(1)[0]; snprintf(p->name, sizeof p->name, "%s", S(2)); snprintf(p->poster, sizeof p->poster, "%s", S(3)); snprintf(p->back, sizeof p->back, "%s", S(4)); p->ov = *S(5) ? strdup(S(5)) : NULL;
    p->vote = (float)N(6); p->votes = (int)N(7); p->year = (int)N(8); p->runtime = (int)N(9); p->src = (int)N(10); p->score = (float)N(11); p->code = (int)N(12); const cJSON *g; p->ng = 0; cJSON_ArrayForEach(g, cJSON_GetArrayItem(o, 13)) if (p->ng < 6) p->gen[p->ng++] = (unsigned short)g->valueint; snprintf(p->lang, sizeof p->lang, "%s", S(14));
    p->md = cJSON_GetArraySize(o) > 15 ? (unsigned)N(15) : mood_bits(p->ty, p->gen, p->ng, p->runtime, p->vote, NULL, 0, p->imdb); /* (a pool kept before the moods: from its genres) */
    #undef S
    #undef N
  }
  cJSON_Delete(j); ver++; }
int taste_ready(void) { return npool ? (poolCold ? 2 : 1) : 0; }

/* picks from the first frame: a profile with no pool gets one at once from what the device keeps (its library, marks,
   starts, the synced history, the kept graph's facts: no network), then the full build refines it straight after; with
   nothing kept yet (a new device), a small build over the network first (a few seconds), then the full one. A pool
   that is there shows at once and is refreshed once a day a while after the app settles, as before. */
static int quickSoon, quickNet; static unsigned coldLib;
static void on_switch(void) { chosenMood = -1; moodFromMore = -1; pool_load(); buildAfter = npool && !poolQuick ? app_now() + 20 : app_now(); quickSoon = !npool; buildDay = 0; ver++; }
void taste_init(void) { profiles_on_switch(on_switch); pool_load(); if (getenv("SB_TASTE_MOOD")) chosenMood = atoi(getenv("SB_TASTE_MOOD")); /* (development: a mood lit from the start, for a picture) */ if (getenv("SB_TASTE_NOPOOL")) pool_free(); /* (development: as a profile with no pool yet) */ buildAfter = npool && !poolQuick ? 25 : 0; quickSoon = !npool; if (getenv("SB_TASTE_REBUILD")) { rebuildSoon = 1; poolAt = 0; } } /* (development: SB_TASTE_REBUILD=1 builds again at start, to measure a day's build) */
static void trakt_ask(Job *j);
static void start_worker(void);
static void taste_audit(void);
static void sims_tick(void);
void taste_tick(int playing) {
  if (!SB_TASTE_ROW && !SB_TASTE_MORE) return;
  __atomic_store_n(&running, __atomic_load_n(&running, __ATOMIC_RELAXED) ? (playing ? 2 : 1) : 0, __ATOMIC_RELAXED);
  if (job && jobDone) { pthread_join(th, NULL); __atomic_store_n(&running, 0, __ATOMIC_RELAXED); jobDone = 0;
    if (job->ok && !strcmp(job->pid, profiles_active())) { pool_free(); pool = job->picks; npool = job->npicks; job->picks = NULL; poolCold = job->out.cold; poolBaseline = job->baseline; poolQuick = job->quick != 0; poolAt = wall(); if (poolCold) coldLib = job->libv; snprintf(poolFor, sizeof poolFor, "%s", job->pid); pool_save(); ver++; }
    last = job->st; fprintf(stderr, "[taste] built%s: %d requests, %d seeds (%d positive), %d titles known, %d picks%s%s, %.1f s (tier %d)\n", job->quick == 1 ? " at once from what is kept" : job->quick == 2 ? " first, small" : "", last.requests, job->out.seeds, job->out.positive, last.nodes, last.picks, job->out.cold ? ", cold start" : "", job->baseline ? ", simpler ordering" : "", last.seconds, last.tier);
    if (job->picks) { for (int i = 0; i < job->npicks; i++) free(job->picks[i].ov); free(job->picks); }
    if (getenv("SB_TASTE_AUDIT")) taste_audit(); /* (development: every moment's row checked, counts only) */
    if (job->quick == 1 && !npool) quickNet = 1; /* (nothing kept to make picks from: a small build over the network next) */
    if (!job->quick) buildDay = today(); free(job->seeds); free(job->excl); free(job->quiet); free(job); job = NULL; }
  sims_tick(); /* (the similar titles' work; the "plays here" check is gone: the owner, 2026-12-01) */
  if (job && __atomic_load_n(&running, __ATOMIC_RELAXED) == 1 && !jobDone && job->xAt > 0 && (job->xwait <= 0 || app_now() - job->xAt > 8) && !job->in.xcode) { job->xwait = 0; start_worker(); } /* (Trakt answered, or took too long) */
  if (job || playing || !SB_TASTE_ROW) return;
  /* a pool made from an empty library (a new device, the library still on its way): made again once the library has come and settled */
  { static unsigned seen; static double changed; unsigned lv = lib_version(); if (lv != seen) { seen = lv; changed = app_now(); }
    if (npool && poolCold && coldLib != lv && app_now() - changed > 3 && (cJSON_GetArraySize(store_node("lib")) > 0 || cJSON_GetArraySize(marks()) > 0)) { coldLib = lv; quickSoon = 1; poolQuick = 1; } }
  if (quickSoon && sb_signed_in()) { quickSoon = 0; job = snapshot(); if (!job) return; if (!job->in.nseeds) { free(job->seeds); free(job->excl); free(job->quiet); free(job); job = NULL; quickNet = 1; return; } /* (nothing watched or marked yet: the small build over the network) */ job->quick = 1; jobDone = 0; stopNow = 0; __atomic_store_n(&running, 1, __ATOMIC_RELAXED); start_worker(); return; } /* (the first pool: on the next frames) */
  if (quickNet && app_now() >= buildAfter && tmdb_has_key() && sb_signed_in()) { quickNet = 0; job = snapshot(); if (!job) return; job->quick = 2; job->in.seedsMax = 5; job->in.rerank = 10; job->in.extras = 0; job->in.atOnce = 4; jobDone = 0; stopNow = 0; __atomic_store_n(&running, 1, __ATOMIC_RELAXED); start_worker(); return; }
  /* time for a build: once a day, a while after the app settled; a new mark re-ranks soon (cached facts: few requests) */
  if (app_now() < buildAfter || !tmdb_has_key() || !sb_signed_in()) return;
  int due = poolQuick || (buildDay != today() && (!npool || wall() - poolAt > 20 * 3600.0 || strcmp(poolFor, profiles_active())));
  if (!due && !rebuildSoon) return; if (rebuildSoon && npool && wall() - poolAt < 90 && !due) return; /* (marks a few at a time: one re-rank for them) */
  rebuildSoon = 0; job = snapshot(); if (!job) return; jobDone = 0; stopNow = 0; __atomic_store_n(&running, 1, __ATOMIC_RELAXED); job->xAt = app_now();
  trakt_ask(job); }
/* Trakt's related titles (linked only): the five strongest loved titles' lists asked first, the build starts when they
   are in or after 8 s (cached 30 days in the graph's facts: the links stay) */
static void on_trakt_rel(int st, const unsigned char *b, size_t n, void *ud) {
  (void)n; int k = (int)(intptr_t)ud; if (!job || !job->xwait) return; job->xwait--; cJSON *j = st == 200 ? net_json(b) : NULL; const cJSON *e; int tv = k >= 1000; k %= 1000;
  cJSON_ArrayForEach(e, j) { if (job->nx >= 60) break; int tm = (int)js_num(js_obj(e, "ids"), "tmdb", 0); if (tm <= 0) continue; snprintf(job->xid[job->nx], 16, "%s", job->seeds[k].id); job->xcode[job->nx] = tm * 2 + tv; job->nx++; }
  net_json_free(j); }
static void start_worker(void) { job->in.xid = (const char (*)[16])job->xid; job->in.xcode = job->xcode; job->in.nx = job->nx;
  if (pthread_create(&th, NULL, worker, job)) { free(job->seeds); free(job->excl); free(job->quiet); free(job); job = NULL; __atomic_store_n(&running, 0, __ATOMIC_RELAXED); } }
static void trakt_ask(Job *j) {
  j->xwait = 0; if (SB_TASTE_TRAKT && scrobble_state() == TRAKT_LINKED && trakt_has_key()) {
    int used[5], nu = 0; for (int t = 0; t < 5; t++) { int b = -1; for (int i = 0; i < j->in.nseeds; i++) { int u = 0; for (int q = 0; q < nu; q++) u |= used[q] == i; if (u || j->seeds[i].w < 3) continue; if (b < 0 || j->seeds[i].w > j->seeds[b].w || (j->seeds[i].w == j->seeds[b].w && j->seeds[i].t > j->seeds[b].t)) b = i; } if (b < 0) break; used[nu++] = b;
      char p[96]; int tv = j->seeds[b].ty == 's'; snprintf(p, sizeof p, "/%s/%s/related?limit=10", tv ? "shows" : "movies", j->seeds[b].id); if (trakt_request(p, on_trakt_rel, (void *)(intptr_t)(b + (tv ? 1000 : 0)))) j->xwait++; } }
  if (!j->xwait) start_worker(); }

/* ---- the pills: For you, the moods, More ---- */
static const char *const MOOD_EN[TMD_N] = { "For you", "Funny", "Thrilling", "Feel-good", "Dark", "Mind-bending", "Romantic", "Scary", "True story", "Epic",
  "Action-packed", "Heartfelt", "Crime", "Sci-fi", "Animated", "Family", "Award winners", "Surprise me", "More" };
static const char *const MOOD_IC[TMD_N] = { "tmd_foryou", "tmd_funny", "tmd_thrill", "tmd_feelgood", "tmd_dark", "tmd_mind", "tmd_romance", "tmd_scary", "tmd_true", "tmd_epic",
  "tmd_action", "tmd_heart", "tmd_crime", "tmd_scifi", "tmd_anim", "tmd_family", "tmd_award", "tmd_surprise", "tmd_more" };
const char *taste_moment_name(int m) { return m >= 0 && m < TMD_N ? T(MOOD_EN[m]) : ""; }
const char *taste_moment_icon(int m) { return m >= 0 && m < TMD_N ? MOOD_IC[m] : "tmd_foryou"; }
const char *taste_mood_en(int m);
const char *taste_mood_en(int m) { return m >= 0 && m < TMD_N ? MOOD_EN[m] : NULL; } /* (the fit check) */
/* how often this profile takes a mood ("tasteMoods" { "3": [count, last] }, halved every 30 days): the line learns */
static float mood_use(int m) { char k[8]; snprintf(k, sizeof k, "%d", m); const cJSON *e = cJSON_GetObjectItemCaseSensitive(store_node("tasteMoods"), k); if (!cJSON_IsArray(e)) return 0;
  double c = cJSON_GetArrayItem(e, 0)->valuedouble, t = cJSON_GetArrayItem(e, 1)->valuedouble; return (float)(c * pow(0.5, (wall() - t) / (30 * 86400.0))); }
static void mood_used(int m, float w) { if (m <= TMD_FORYOU || m >= TMD_MORE) return; char k[8]; snprintf(k, sizeof k, "%d", m); const cJSON *cur = store_node("tasteMoods"); cJSON *n = cJSON_IsObject(cur) ? cJSON_Duplicate(cur, 1) : cJSON_CreateObject();
  float c = mood_use(m) + w; cJSON_DeleteItemFromObjectCaseSensitive(n, k); cJSON *e = cJSON_AddArrayToObject(n, k); cJSON_AddItemToArray(e, cJSON_CreateNumber(c > 50 ? 50 : c)); cJSON_AddItemToArray(e, cJSON_CreateNumber(wall())); store_set_node("tasteMoods", n); }
void taste_pick_moment(int m) { if (m == TMD_MORE) return; int v = m > TMD_FORYOU && m < TMD_MORE ? m : -1; if (v == chosenMood) return;
  if (v > 0) { TasteMoment M; taste_moment(&M); int in = 0; for (int i = 0; i < M.nchips; i++) in |= M.chips[i] == v; if (!in) moodFromMore = v; } /* (from More: in the line for the visit) */
  chosenMood = v; mood_used(v, 1); ver++; }
/* the picks a row may show (never a card without its name or poster, nor one watched, in the library, Not for me,
   failing to play or resting), in the pool's order */
static int lib_watched_now(const char *id);
static int pick_ok(const Pick *p, double now, const cJSON *rest) { if (!p->name[0] || !p->poster[0] || taste_hidden(p->imdb) || lib_watched_now(p->imdb) || lib_has(p->imdb)) return 0; return js_num(cJSON_GetObjectItemCaseSensitive(rest, p->imdb), "z", 0) <= now; }
static float pick_score(const Pick *p) { return p->src == 0 ? p->score : p->score * 0.5f + (p->src >= 3 ? 0.15f : 0.25f); } /* (a reason's title rises inside the row, below the strongest picks) */
#define MOOD_MIN 10                                               /* a mood shows only with this many picks of its own */
/* the moods ranked for this profile: how much of its picks' weight falls in each, and how often it takes it; a mood
   whose first picks are mostly another's (or For you's) left out, so each pill shows something of its own */
static int moodRank[TMD_N], nMoodRank; static unsigned moodVer = ~0u;
static void moods_rank(void) {
  if (moodVer == ver) return; moodVer = ver; nMoodRank = 0; if (!npool) return; double now = wall(); const cJSON *rest = store_node("tasteRest");
  int *ok = malloc(sizeof(int) * (size_t)npool), n = 0; for (int i = 0; i < npool; i++) if (pick_ok(&pool[i], now, rest)) ok[n++] = i;
  for (int i = 1; i < n; i++) { int v = ok[i], k = i - 1; while (k >= 0 && pick_score(&pool[ok[k]]) < pick_score(&pool[v])) { ok[k + 1] = ok[k]; k--; } ok[k + 1] = v; } /* (best first) */
  float tot = 0; for (int i = 0; i < n; i++) tot += fmaxf(pick_score(&pool[ok[i]]), 0.01f);
  int top[TMD_N][10], ntop[TMD_N]; float val[TMD_N]; int cnt[TMD_N];
  for (int m = TMD_FUNNY; m < TMD_MORE; m++) { ntop[m] = 0; cnt[m] = 0; float w = 0; for (int i = 0; i < n; i++) if (pool[ok[i]].md & (1u << m)) { cnt[m]++; w += fmaxf(pick_score(&pool[ok[i]]), 0.01f); if (ntop[m] < 10) top[m][ntop[m]++] = ok[i]; }
    val[m] = (tot > 0 ? w / tot : 0) + 0.04f * fminf(mood_use(m), 10); }
  int fy[6], nfy = n < 6 ? n : 6; for (int i = 0; i < nfy; i++) fy[i] = ok[i];
  int used[TMD_N] = { 0 };
  for (;;) { int b = -1; for (int m = TMD_FUNNY; m < TMD_SURPRISE; m++) if (!used[m] && cnt[m] >= MOOD_MIN && (b < 0 || val[m] > val[b])) b = m; if (b < 0) break; used[b] = 1;
    int same = 0; for (int i = 0; i < 6 && i < ntop[b]; i++) for (int k = 0; k < nfy; k++) same += top[b][i] == fy[k]; if (same >= 4) continue; /* (its first six mostly For you's own) */
    int dup = 0; for (int r = 0; r < nMoodRank && !dup; r++) { int o = moodRank[r], c = 0; for (int i = 0; i < ntop[b]; i++) for (int k = 0; k < ntop[o]; k++) c += top[b][i] == top[o][k]; dup = c >= 6; } if (dup) continue; /* (nearly another mood's row) */
    moodRank[nMoodRank++] = b; }
  if (n >= MOOD_MIN) moodRank[nMoodRank++] = TMD_SURPRISE; /* (a dip off the usual order, in More) */
  free(ok); }
int taste_moods_more(int *out, int max) { moods_rank(); TasteMoment M; taste_moment(&M); int k = 0;
  for (int r = 0; r < nMoodRank && k < max; r++) { int m = moodRank[r], in = 0; for (int i = 0; i < M.nchips; i++) in |= M.chips[i] == m; if (!in) out[k++] = m; } return k; }
/* each moment's few approved lines (as the loading lines: never more than one line, never in place of real information) */
static const char *const LINES[TM_N][3] = {
  { "Right where you left off", "One more episode?", "The story goes on" },
  { "Something new to start", "A first episode tonight", "Your next show" },
  { "A change of pace", "Something different now", "Not more of the same" },
  { "Something off your usual path", "Take a chance on one", "Out of left field" },
  { "Fits in a short break", "A quick one", "In and out in half an hour" },
  { "For a quiet evening", "Kick back with one of these", "Easy on a weeknight" },
  { "Big films for tonight", "The night is long", "Lights down, film on" },
  { "Something for everyone", "Fun for the whole room", "All ages welcome" },
  { "Short and sweet", "Before bed", "Light and short" },
  { "A gentle start", "Easy watching", "Familiar and good" } };
const char *taste_line_en(int m, int k) { return m >= 0 && m < TM_N && k >= 0 && k < 3 ? LINES[m][k] : NULL; } /* (the fit check) */
static const char *const DAYS[7] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
static const char *calls_key(const char *kind, const char *which, char *out, size_t cap) { snprintf(out, cap, "%s:%s", kind, which); return out; }
static int call_retired(const char *k) { const cJSON *c = cJSON_GetObjectItemCaseSensitive(store_node("tasteCalls"), k); return js_num(c, "miss", 0) >= 3; }
static char callId[24], callKey[48]; static int callUsed;
static const Pick *any_pick(const char *imdb) { return pool_find(imdb); }
static const char *title_name(const char *id) { const Pick *p = any_pick(id); if (p && p->name[0]) return p->name; cJSON *l = lib_get(id); const char *n = js_str(l, "name", ""); return *n ? n : NULL; }
void taste_moment(TasteMoment *M) {
  memset(M, 0, sizeof *M); double now = wall(); TcCtx c; ctx_now(&c, now); static TcStart st[400]; int n = starts_load(st, 400); float p[TM_N];
  { const cJSON *mk; int fam = 0; cJSON_ArrayForEach(mk, marks()) (void)mk; for (int i = 0; i < n; i++) fam += st[i].label == TM_FAMILY; c.family = fam >= 3; c.multi = 0; }
  timeMoment = tc_moment(st, n, &c, p); M->moment = TMD_FORYOU; M->chosen = chosenMood > TMD_FORYOU ? chosenMood : TMD_FORYOU;
  /* the pills: For you, a mood taken from More (for the visit), the moods this profile leans to, More */
  moods_rank(); M->chips[M->nchips++] = TMD_FORYOU; int ranked = 0, line = 0; for (int r = 0; r < nMoodRank; r++) ranked |= moodRank[r] == moodFromMore;
  if (moodFromMore > TMD_FORYOU && ranked) { M->chips[M->nchips++] = moodFromMore; line++; }
  for (int r = 0; r < nMoodRank && line < TASTE_LINE_MOODS; r++) { int m = moodRank[r]; if (m == TMD_SURPRISE || m == moodFromMore) continue; M->chips[M->nchips++] = m; line++; }
  { int more = 0; for (int r = 0; r < nMoodRank; r++) { int in = 0; for (int i = 0; i < M->nchips; i++) in |= M->chips[i] == moodRank[r]; more |= !in; } if (more) M->chips[M->nchips++] = TMD_MORE; }
  /* a specific call, only when sure, never on a locked profile */
  callId[0] = 0; callKey[0] = 0; callUsed = 0; int locked = profiles_locked(profiles_active()); char k[48];
  if (!locked && M->chosen == TMD_FORYOU) {
    /* a followed show's new episode today, started such days at least 70 % of at least 5 times */
    if (!M->call && c.newEp) { int days = 0, took = 0; for (int i = 0; i < n; i++) if (st[i].c.newEp) { days++; took += st[i].label == TM_KEEP; }
      ItemList cw; memset(&cw, 0, sizeof cw); /* (filled only when the test reaches lib_cw_items: cleared below either way) */ if (days >= 5 && took * 10 >= days * 7 && lib_cw_items(&cw) > 0) { for (int i = 0; i < cw.n && !M->call; i++) if (cw.items[i].newEp > 0) { calls_key("ep", cw.items[i].id, k, sizeof k); if (call_retired(k)) continue;
          snprintf(M->line, sizeof M->line, "%s", T1("New episode of {name} is out", "name", cw.items[i].name)); M->call = 1; snprintf(callId, sizeof callId, "%s", cw.items[i].id); snprintf(callKey, sizeof callKey, "%s", k); } }
      itemlist_clear(&cw); }
    int kind = 0, gen = 0; char which[16];
    if (!M->call && tc_pattern(st, n, &c, &kind, which, sizeof which, &gen)) {
      if (kind == TC_CALL_NIGHT) { const char *nm = title_name(which); calls_key("night", which, k, sizeof k); if (nm && !call_retired(k)) { char e[64]; snprintf(e, sizeof e, "%s night is {name} night", DAYS[c.wday]); snprintf(M->line, sizeof M->line, "%s", T1(e, "name", nm)); M->call = 1; snprintf(callId, sizeof callId, "%s", which); snprintf(callKey, sizeof callKey, "%s", k); } }
      else if (kind == TC_CALL_GENRE) { const char *gn = tg_genre_name(gen); calls_key("genre", gn, k, sizeof k); if (*gn && !call_retired(k)) { char e[64]; snprintf(e, sizeof e, "%s again: {genre}", DAYS[c.wday]); snprintf(M->line, sizeof M->line, "%s", T1(e, "genre", T(gn))); M->call = 2; snprintf(callKey, sizeof callKey, "%s", k); } } }
    /* the next one is out: a series this profile loves has new episodes */
    if (!M->call) { ItemList cw; if (lib_cw_items(&cw) > 0) for (int i = 0; i < cw.n && !M->call; i++) { if (cw.items[i].newEp <= 0 || taste_mark(cw.items[i].id) != TASTE_LOVE) continue; calls_key("next", cw.items[i].id, k, sizeof k); if (call_retired(k)) continue;
        snprintf(M->line, sizeof M->line, "%s", T1("The next one is out: {name}", "name", cw.items[i].name)); M->call = 1; snprintf(callId, sizeof callId, "%s", cw.items[i].id); snprintf(callKey, sizeof callKey, "%s", k); }
      itemlist_clear(&cw); }
    /* still on the list: in the library three weeks or more, never started (once per title) */
    if (!M->call) { const cJSON *l; cJSON *lib = store_node("lib"); const char *seen = store_get("tasteListed", "");
      cJSON_ArrayForEach(l, lib) { const char *id = js_str(l, "_id", l->string); if (!imdb_id(id) || js_bool(l, "removed", 0) || strstr(seen, id)) continue; const cJSON *s = js_obj(l, "state"); if (js_num(s, "overallTimeWatched", 0) > 0 || js_num(s, "timesWatched", 0) > 0) continue;
        const char *ct = js_str(l, "_ctime", ""); struct tm tm0; memset(&tm0, 0, sizeof tm0); if (sscanf(ct, "%d-%d-%d", &tm0.tm_year, &tm0.tm_mon, &tm0.tm_mday) < 3) continue; tm0.tm_year -= 1900; tm0.tm_mon--; if (now - (double)timegm(&tm0) < 21 * 86400.0) continue;
        const char *nm = js_str(l, "name", ""); if (!*nm) continue; snprintf(M->line, sizeof M->line, "%s", T1("Still on your list: {name}", "name", nm)); M->call = 3; snprintf(callId, sizeof callId, "%s", id); calls_key("list", id, callKey, sizeof callKey); break; } } }
  if (!M->call) { int d = today(); const char *ln = LINES[timeMoment][(unsigned)(d * 7 + timeMoment + (int)(app_now() / 3600)) % 3]; snprintf(M->line, sizeof M->line, "%s", T(ln)); } }

/* ---- the row ---- */
static void fill_item(Item *it, const Pick *p) {
  cJSON *m = cJSON_CreateObject(); cJSON_AddStringToObject(m, "id", p->imdb); cJSON_AddStringToObject(m, "type", p->ty == 's' ? "series" : "movie"); cJSON_AddStringToObject(m, "name", p->name);
  char u[160]; if (p->poster[0]) { snprintf(u, sizeof u, "https://image.tmdb.org/t/p/w342%s", p->poster); cJSON_AddStringToObject(m, "poster", u); }
  if (p->back[0]) { snprintf(u, sizeof u, "https://image.tmdb.org/t/p/w1280%s", p->back); cJSON_AddStringToObject(m, "background", u); }
  if (p->ov) cJSON_AddStringToObject(m, "description", p->ov); if (p->year) cJSON_AddNumberToObject(m, "year", p->year);
  if (p->runtime) { char r[24]; snprintf(r, sizeof r, "%d min", p->runtime); cJSON_AddStringToObject(m, "runtime", r); } if (p->vote > 0) cJSON_AddNumberToObject(m, "imdbRating", roundf(p->vote * 10) / 10);
  sb_fill_item(it, m, p->ty == 's' ? "series" : "movie"); cJSON_Delete(m); }
static int lib_watched_now(const char *id) { cJSON *l = lib_get(id); const cJSON *s = js_obj(l, "state"); return js_num(s, "overallTimeWatched", 0) > 5 * 60000.0 || js_num(s, "timesWatched", 0) > 0; }
int taste_row(ItemList *out, int max) {
  memset(out, 0, sizeof *out); if (!SB_TASTE_ROW) return 0; TasteMoment M; taste_moment(&M); out->items = calloc((size_t)max + 1, sizeof(Item)); if (!out->items) return 0;
  int mood = M.chosen > TMD_FORYOU && M.chosen < TMD_MORE ? M.chosen : 0;
  /* For you: a specific call's title first */
  if (!mood && M.call == 1) { ItemList cw; if (lib_cw_items(&cw) > 0) for (int i = 0; i < cw.n && !out->n; i++) { if (strcmp(cw.items[i].type, "series") || taste_hidden(cw.items[i].id) || strcmp(cw.items[i].id, callId)) continue; out->items[out->n++] = cw.items[i]; } itemlist_clear(&cw); }
  if (!mood && M.call && callId[0] && M.call != 1) { cJSON *l = lib_get(callId); const Pick *p = pool_find(callId);
    if (p && p->poster[0]) fill_item(&out->items[out->n++], p); else if (l && js_str(l, "poster", "")[0]) { Item it; memset(&it, 0, sizeof it); snprintf(it.id, sizeof it.id, "%s", callId); snprintf(it.type, sizeof it.type, "%s", js_str(l, "type", "movie")); snprintf(it.name, sizeof it.name, "%s", js_str(l, "name", "")); snprintf(it.poster, sizeof it.poster, "%s", js_str(l, "poster", "")); out->items[out->n++] = it; } }
  if (!npool) return out->n;
  /* the pool: For you's own picks and the reasons that rise inside it (Because, gems, new); a mood: only its own */
  TcItem *ti = calloc((size_t)npool + 1, sizeof *ti); int m = 0; double now = wall(); const cJSON *rest = store_node("tasteRest");
  for (int i = 0; i < npool; i++) { const Pick *p = &pool[i]; if (!pick_ok(p, now, rest)) continue; if (mood && !(p->md & (1u << mood))) continue;
    int dup = 0; for (int k = 0; k < out->n && !dup; k++) dup = !strcmp(out->items[k].id, p->imdb); if (dup) continue;
    TcItem *t = &ti[m++]; t->idx = i; t->series = p->ty == 's'; t->runtime = p->runtime; t->ng = p->ng; memcpy(t->gen, p->gen, sizeof t->gen); t->score = pick_score(p); }
  if (mood == TMD_SURPRISE) for (int i = 0; i < m; i++) { const Pick *p = &pool[ti[i].idx]; ti[i].score = (p->vote - 6) / 4 + ((unsigned)(p->code * 2654435761u >> 20) % 100) / 100.0f; } /* (confident, off the usual order) */
  if (!mood && !poolBaseline) { static TcStart st[400]; int n = starts_load(st, 400); TcCtx c; ctx_now(&c, now); float p[TM_N]; tc_predict(st, n, &c, p); tc_order(ti, m, p, timeMoment); } /* (For you: what fits the time of day lifts it, unseen) */
  else for (int i = 1; i < m; i++) { TcItem v = ti[i]; int k = i - 1; while (k >= 0 && ti[k].score < v.score) { ti[k + 1] = ti[k]; k--; } ti[k + 1] = v; }
  if (!mood && timeMoment == TM_FAMILY) { int k = 0; for (int i = 0; i < m; i++) { const Pick *p = &pool[ti[i].idx]; if (!has_g(p->gen, p->ng, 27)) ti[k++] = ti[i]; } m = k; }
  for (int i = 0; i < m && out->n < max; i++) { fill_item(&out->items[out->n++], &pool[ti[i].idx]);
    if (!mood && out->n == 5 && out->n < max && (today() % 3) == 0 && timeMoment != TM_NEWSERIES) { /* watch again: a loved film not seen for two years, every third day, sixth in For you */
      const cJSON *mk; cJSON_ArrayForEach(mk, marks()) { if (js_num(mk, "m", 0) != TASTE_LOVE || strcmp(js_str(mk, "ty", ""), "movie")) continue; cJSON *l = lib_get(mk->string); double t; if (!l || !js_str(l, "poster", "")[0] || lib_signal(l, &t) == 0 || !t || now - t < 730 * 86400.0) continue;
        Item it; memset(&it, 0, sizeof it); snprintf(it.id, sizeof it.id, "%s", mk->string); snprintf(it.type, sizeof it.type, "movie"); snprintf(it.name, sizeof it.name, "%s", js_str(l, "name", "")); snprintf(it.poster, sizeof it.poster, "%s", js_str(l, "poster", "")); out->items[out->n++] = it; break; } } }
  free(ti); out->total = out->n; return out->n; }
/* resting and the fallback's count: a pick shown counts once a day */
void taste_row_shown(const Item *it, int place) {
  if (!it || place > 8 || !imdb_id(it->id)) return; static char seenToday[64][16]; static int nSeen, seenDay; int d = today(); if (d != seenDay) { seenDay = d; nSeen = 0; }
  for (int i = 0; i < nSeen; i++) if (!strcmp(seenToday[i], it->id)) return; if (nSeen < 64) snprintf(seenToday[nSeen++], 16, "%s", it->id);
  const cJSON *cur = store_node("tasteRest"); cJSON *n = cJSON_IsObject(cur) ? cJSON_Duplicate(cur, 1) : cJSON_CreateObject(); const cJSON *e = cJSON_GetObjectItemCaseSensitive(n, it->id); double now = wall();
  TcRest R = { js_num(e, "f", 0), js_num(e, "l", 0), js_num(e, "z", 0), (int)js_num(e, "d", 0), (int)js_num(e, "o", 0) }; tc_rest_shown(&R, now); /* (the rule: core/tastectx.c, tested) */
  cJSON_DeleteItemFromObjectCaseSensitive(n, it->id); cJSON *x = cJSON_CreateObject(); cJSON_AddNumberToObject(x, "f", R.first); cJSON_AddNumberToObject(x, "l", R.last); cJSON_AddNumberToObject(x, "d", R.days); if (R.sleep > 0) cJSON_AddNumberToObject(x, "z", R.sleep); if (R.opened) cJSON_AddNumberToObject(x, "o", 1); cJSON_AddItemToObject(n, it->id, x);
  while (cJSON_GetArraySize(n) > 400) cJSON_DeleteItemFromObject(n, n->child->string);
  store_set_node("tasteRest", n);
  { const cJSON *f0 = store_node("tasteFall"); cJSON *f = cJSON_IsObject(f0) ? cJSON_Duplicate(f0, 1) : cJSON_CreateObject(); if (!js_num(f, "f", 0)) cJSON_AddNumberToObject(f, "f", now);
    if (day_n(js_num(f, "ld", 0)) != day_n(now)) { double dd = js_num(f, "d", 0) + 1; cJSON_DeleteItemFromObjectCaseSensitive(f, "d"); cJSON_AddNumberToObject(f, "d", dd); cJSON_DeleteItemFromObjectCaseSensitive(f, "ld"); cJSON_AddNumberToObject(f, "ld", now); }
    store_set_node("tasteFall", f); }
  if (callKey[0] && !callUsed && place == 0) { callUsed = 1; const cJSON *c0 = store_node("tasteCalls"); cJSON *c = cJSON_IsObject(c0) ? cJSON_Duplicate(c0, 1) : cJSON_CreateObject(); cJSON *e2 = cJSON_GetObjectItemCaseSensitive(c, callKey);
    if (!e2) { e2 = cJSON_CreateObject(); cJSON_AddNumberToObject(e2, "miss", 0); cJSON_AddItemToObject(c, callKey, e2); } cJSON_ReplaceItemInObject(e2, "miss", cJSON_CreateNumber(js_num(e2, "miss", 0) + 1)); /* (shown: a miss until it is started) */
    while (cJSON_GetArraySize(c) > 100) cJSON_DeleteItemFromObject(c, c->child->string); store_set_node("tasteCalls", c);
    if (!strncmp(callKey, "list:", 5)) { char b[2048]; snprintf(b, sizeof b, "%s %s", callId, store_get("tasteListed", "")); b[1500] = 0; store_set("tasteListed", b); } } }
void taste_row_opened(const char *id) {
  if (!id || !imdb_id(id)) return; if (chosenMood > TMD_FORYOU) mood_used(chosenMood, 2); /* (a pick opened from a mood: it counts more) */ const cJSON *cur = store_node("tasteRest"); cJSON *e = cJSON_GetObjectItemCaseSensitive(cur, id);
  if (e && !js_num(e, "o", 0)) { cJSON *n = cJSON_Duplicate(cur, 1); cJSON *x = cJSON_GetObjectItemCaseSensitive(n, id); cJSON_AddNumberToObject(x, "o", 1); store_set_node("tasteRest", n); }
  if (callKey[0] && callId[0] && !strcmp(callId, id)) { const cJSON *c0 = store_node("tasteCalls"); cJSON *c = cJSON_IsObject(c0) ? cJSON_Duplicate(c0, 1) : cJSON_CreateObject(); cJSON_DeleteItemFromObjectCaseSensitive(c, callKey); store_set_node("tasteCalls", c); } } /* (it was right: its misses forgotten) */

/* ---- More like this: its own worker per request (a title page waits on it), the facts file shared ---- */
typedef struct { char type[16], id[24]; TasteSimCb cb; void *ud; TgPick out[40]; int n; Pick picks[40]; int np; TasteSeed *seeds; int nseeds; char (*excl)[16]; int nexcl; volatile int done; int tierv; } SimJob;
static SimJob *sims[4];
static void *sim_worker(void *a) {
  plat_thread_background(10); SimJob *s = a; TgGraph g; tg_init(&g); pthread_mutex_lock(&gmu);
  { size_t n = 0; unsigned char *b = cache_read(graph_key(), 180 * 86400L, &n); if (b) { cJSON *x = cJSON_Parse((const char *)b); free(b); if (x) { tg_load(&g, x); cJSON_Delete(x); } } }
  pthread_mutex_unlock(&gmu);
  volatile int stop = 0; FetchCtx fc = { 0, &stop, 0 }; TgInput in; memset(&in, 0, sizeof in); in.now = wall(); in.atOnce = s->tierv == 0 ? 2 : 4; in.seeds = s->seeds; in.nseeds = s->nseeds; in.excl = (const char (*)[16])s->excl; in.nexcl = s->nexcl;
  TasteSeed root; memset(&root, 0, sizeof root); snprintf(root.id, sizeof root.id, "%s", s->id); root.ty = s->type[0] == 's' ? 's' : 'm'; tg_resolve(&g, &root, 1, fetch, &fc, &stop);
  int code = tg_find(&g, s->id); if (code > 0) s->n = tg_similar(&g, code, 0, &in, fetch, &fc, s->out, 40, &stop);
  for (int i = 0; i < s->n && s->np < 40; i++) { TgNode *x = tg_get(&g, s->out[i].code); if (!x || !x->imdb[0]) continue; Pick *q = &s->picks[s->np++]; memset(q, 0, sizeof *q); snprintf(q->imdb, sizeof q->imdb, "%s", x->imdb); q->ty = (x->code & 1) ? 's' : 'm';
    snprintf(q->name, sizeof q->name, "%s", x->name ? x->name : ""); snprintf(q->poster, sizeof q->poster, "%s", x->poster ? x->poster : ""); snprintf(q->back, sizeof q->back, "%s", x->back ? x->back : ""); q->ov = x->ov ? strdup(x->ov) : NULL; q->vote = x->vote; q->year = x->year; q->runtime = x->runtime; }
  if (fc.n) { pthread_mutex_lock(&gmu); cJSON *sv = tg_save(&g, 1500); char *t = cJSON_PrintUnformatted(sv); cJSON_Delete(sv); if (t) { cache_write(graph_key(), (const unsigned char *)t, strlen(t)); free(t); } pthread_mutex_unlock(&gmu); }
  fprintf(stderr, "[taste] more like this: %d requests, %d titles\n", fc.n, s->np); tg_free(&g); __sync_synchronize(); s->done = 1; return NULL; }
void taste_similar(const char *type, const char *id, TasteSimCb cb, void *ud) {
  if (!SB_TASTE_MORE || !id || !imdb_id(id) || !tmdb_has_key()) { cb(NULL, ud); return; }
  int slot = -1; for (int i = 0; i < 4; i++) if (!sims[i]) { slot = i; break; } if (slot < 0) { cb(NULL, ud); return; }
  SimJob *s = calloc(1, sizeof *s); snprintf(s->type, sizeof s->type, "%s", type ? type : "movie"); snprintf(s->id, sizeof s->id, "%s", id); s->cb = cb; s->ud = ud; s->tierv = tier();
  s->seeds = calloc(2001, sizeof(TasteSeed)); const cJSON *m; cJSON_ArrayForEach(m, marks()) if (s->nseeds < 2000 && m->string && js_num(m, "m", 0) == 1) { snprintf(s->seeds[s->nseeds].id, 16, "%s", m->string); s->seeds[s->nseeds].w = -3; s->nseeds++; }
  s->excl = calloc(2001, 16); cJSON_ArrayForEach(m, marks()) if (s->nexcl < 2000 && m->string && js_num(m, "m", 0) == 1) snprintf(s->excl[s->nexcl++], 16, "%s", m->string);
  pthread_t t; if (pthread_create(&t, NULL, sim_worker, s)) { free(s->seeds); free(s->excl); free(s); cb(NULL, ud); return; } pthread_detach(t); sims[slot] = s; }
static void sims_tick(void) {
  for (int i = 0; i < 4; i++) { SimJob *s = sims[i]; if (!s || !s->done) continue; sims[i] = NULL; ItemList *l = calloc(1, sizeof *l); l->items = calloc((size_t)s->np + 1, sizeof(Item));
    for (int k = 0; k < s->np; k++) { if (!strcmp(s->picks[k].imdb, s->id) || taste_hidden(s->picks[k].imdb)) continue; fill_item(&l->items[l->n++], &s->picks[k]); } l->total = l->n;
    for (int k = 0; k < s->np; k++) free(s->picks[k].ov); TasteSimCb cb = s->cb; void *ud = s->ud; free(s->seeds); free(s->excl); free(s); if (l->n) cb(l, ud); else { itemlist_free(l); cb(NULL, ud); } } }

/* ---- the "plays here" check: the first five picks, when idle, one addon at a time, stream lists only (never a
   debrid link resolved, a stream opened or a torrent started); stops on any key, a film, a slow addon ---- */
/* development (SB_TASTE_AUDIT=1): each moment's row and the pool checked for what must never show (counts, never a title) */
static void taste_audit(void) {
  int bad = 0, rows = 0, items = 0, yr = 1970 + (int)(wall() / 31557600.0);
  for (int i = 0; i < npool; i++) { const Pick *p = &pool[i]; if (!p->name[0] || !p->poster[0] || !p->imdb[0] || p->year > yr) { bad++; fprintf(stderr, "[audit] pool %d: name %d poster %d id %d year ahead %d\n", i, !!p->name[0], !!p->poster[0], !!p->imdb[0], p->year > yr); } }
  { TasteMoment M; chosenMood = -1; ver++; taste_moment(&M); char l[160] = ""; for (int i = 0; i < M.nchips; i++) snprintf(l + strlen(l), sizeof l - strlen(l), " %s", taste_mood_en(M.chips[i])); int mo[TMD_N], nmo = taste_moods_more(mo, TMD_N); char ml[300] = ""; for (int i = 0; i < nmo; i++) snprintf(ml + strlen(ml), sizeof ml - strlen(ml), " %s", taste_mood_en(mo[i]));
    char cn[400] = ""; for (int m = TMD_FUNNY; m < TMD_MORE; m++) { int c = 0; for (int i = 0; i < npool; i++) c += !!(pool[i].md & (1u << m)); snprintf(cn + strlen(cn), sizeof cn - strlen(cn), " %s %d,", taste_mood_en(m), c); }
    fprintf(stderr, "[audit] pills:%s | more:%s\n[audit] picks per mood:%s\n", l, ml, cn); }
  int keep = chosenMood; for (int m = -1; m < TMD_MORE; m++) { chosenMood = m > TMD_FORYOU ? m : -1; ver++; ItemList r; int n = taste_row(&r, 12); rows++;
    for (int i = 0; i < n; i++) { const Item *it = &r.items[i]; int dup = 0; for (int k = 0; k < i; k++) dup |= !strcmp(r.items[k].id, it->id);
      int prob = !it->name[0] || !it->poster[0] || taste_hidden(it->id) || dup || (strcmp(it->type, "series") && lib_watched_now(it->id)); items++;
      if (m > TMD_FORYOU && m != TMD_SURPRISE) { const Pick *pk = pool_find(it->id); if (pk && !(pk->md & (1u << m))) prob = 1; }
      if (prob) { bad++; fprintf(stderr, "[audit] moment %d place %d: name %d poster %d hidden %d dup %d watched %d\n", m, i, !!it->name[0], !!it->poster[0], taste_hidden(it->id), dup, lib_watched_now(it->id)); } }
    itemlist_clear(&r); }
  chosenMood = keep; ver++;
  fprintf(stderr, "[audit] pool %d, %d rows, %d cards: %d problems\n", npool, rows, items, bad); }
