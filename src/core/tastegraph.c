/* Taste's engine (see tastegraph.h). Written for this app: ideas and numbers from a public description of another
   recommender (seed weights, the one-hop tally kept as the baseline the tests compare against), no code taken. */
#include "core/tastegraph.h"
#include "core/tastectx.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <pthread.h>
#include <time.h>

static void node_free(TgNode *n) { free(n->name); free(n->poster); free(n->back); free(n->ov); }
void tg_init(TgGraph *g) { memset(g, 0, sizeof *g); }
void tg_free(TgGraph *g) { for (int i = 0; i < g->nn; i++) node_free(&g->n[i]); free(g->n); free(g->ix); free(g->f); memset(g, 0, sizeof *g); }
static unsigned hint(int c) { unsigned h = (unsigned)c * 2654435761u; return h ^ (h >> 15); }
static void reindex(TgGraph *g) {
  int cap = 64; while (cap < g->nn * 2 + 2) cap <<= 1; free(g->ix); g->ix = malloc(sizeof(int) * (size_t)cap); g->icap = cap; for (int i = 0; i < cap; i++) g->ix[i] = -1;
  for (int i = 0; i < g->nn; i++) { unsigned h = hint(g->n[i].code) & (unsigned)(cap - 1); while (g->ix[h] >= 0) h = (h + 1) & (unsigned)(cap - 1); g->ix[h] = i; } }
static int idx_of(const TgGraph *g, int code) { if (!g->icap) return -1; unsigned h = hint(code) & (unsigned)(g->icap - 1); while (g->ix[h] >= 0) { if (g->n[g->ix[h]].code == code) return g->ix[h]; h = (h + 1) & (unsigned)(g->icap - 1); } return -1; }
TgNode *tg_get(TgGraph *g, int code) { int i = idx_of(g, code); return i >= 0 ? &g->n[i] : NULL; }
static TgNode *tg_add(TgGraph *g, int code) {
  TgNode *x = tg_get(g, code); if (x) return x; if (code <= 0) return NULL;
  if (g->nn == g->cap) { int nc = g->cap ? g->cap * 2 : 256; TgNode *n = realloc(g->n, sizeof(TgNode) * (size_t)nc); if (!n) return NULL; g->n = n; g->cap = nc; }
  TgNode *n = &g->n[g->nn++]; memset(n, 0, sizeof *n); n->code = code;
  if (g->nn * 2 + 2 > g->icap) reindex(g); else { unsigned h = hint(code) & (unsigned)(g->icap - 1); while (g->ix[h] >= 0) h = (h + 1) & (unsigned)(g->icap - 1); g->ix[h] = g->nn - 1; }
  return n; }
int tg_find(const TgGraph *g, const char *imdb) { for (int i = 0; i < g->nf; i++) if (!strcmp(g->f[i].imdb, imdb)) return g->f[i].code; return 0; }
static void find_put(TgGraph *g, const char *imdb, int code) {
  if (!imdb || strncmp(imdb, "tt", 2) || strlen(imdb) >= 16) return; for (int i = 0; i < g->nf; i++) if (!strcmp(g->f[i].imdb, imdb)) { g->f[i].code = code; return; }
  if (g->nf == g->fcap) { int nc = g->fcap ? g->fcap * 2 : 128; TgFind *f = realloc(g->f, sizeof(TgFind) * (size_t)nc); if (!f) return; g->f = f; g->fcap = nc; }
  snprintf(g->f[g->nf].imdb, 16, "%s", imdb); g->f[g->nf].code = code; g->nf++; }

/* ---- TMDB's genres (both kinds of title), for the filter and the moments ---- */
static const struct { int id; const char *n; } GEN[] = { { 28, "Action" }, { 12, "Adventure" }, { 16, "Animation" }, { 35, "Comedy" }, { 80, "Crime" }, { 99, "Documentary" },
  { 18, "Drama" }, { 10751, "Family" }, { 14, "Fantasy" }, { 36, "History" }, { 27, "Horror" }, { 10402, "Music" }, { 9648, "Mystery" }, { 10749, "Romance" },
  { 878, "Science Fiction" }, { 53, "Thriller" }, { 10752, "War" }, { 37, "Western" }, { 10759, "Action & Adventure" }, { 10762, "Kids" }, { 10764, "Reality" },
  { 10765, "Sci-Fi & Fantasy" }, { 10768, "War & Politics" }, { 10766, "Soap" }, { 10767, "Talk" }, { 10763, "News" }, { 0, NULL } };
const char *tg_genre_name(int id) { for (int i = 0; GEN[i].n; i++) if (GEN[i].id == id) return GEN[i].n; return ""; }

/* ---- facts in and out ---- */
static const char *jstr(const cJSON *o, const char *k) { const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k); return cJSON_IsString(v) && v->valuestring ? v->valuestring : ""; }
static double jnum(const cJSON *o, const char *k) { const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k); return cJSON_IsNumber(v) ? v->valuedouble : 0; }
static void put_str(char **dst, const char *s) { if (!s || !*s) return; free(*dst); *dst = strdup(s); }
static void stub_from(TgNode *n, const cJSON *r, int tv) {
  if (n->expanded) return; if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(r, "adult"))) { n->votes = -1; return; } put_str(&n->name, jstr(r, tv ? "name" : "title")); put_str(&n->poster, jstr(r, "poster_path")); put_str(&n->back, jstr(r, "backdrop_path"));
  n->vote = (float)jnum(r, "vote_average"); n->votes = (int)jnum(r, "vote_count"); n->pop = (float)jnum(r, "popularity"); snprintf(n->lang, sizeof n->lang, "%s", jstr(r, "original_language"));
  const char *d = jstr(r, tv ? "first_air_date" : "release_date"); snprintf(n->rel, sizeof n->rel, "%s", d); n->year = (short)atoi(d);
  const cJSON *gi = cJSON_GetObjectItemCaseSensitive(r, "genre_ids"), *e; n->ng = 0; cJSON_ArrayForEach(e, gi) if (cJSON_IsNumber(e) && n->ng < 6) n->gen[n->ng++] = (unsigned short)e->valueint; }
int tg_take_details(TgGraph *g, int code, const cJSON *d, double now) {
  if (!cJSON_IsObject(d) || !jnum(d, "id")) return 0; int tv = code & 1; TgNode *n = tg_add(g, code); if (!n) return 0; int adult = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(d, "adult"));
  put_str(&n->name, jstr(d, tv ? "name" : "title")); put_str(&n->poster, jstr(d, "poster_path")); put_str(&n->back, jstr(d, "backdrop_path"));
  { const char *ov = jstr(d, "overview"); if (*ov) { free(n->ov); n->ov = strndup(ov, 600); } }
  n->vote = (float)jnum(d, "vote_average"); n->votes = (int)jnum(d, "vote_count"); n->pop = (float)jnum(d, "popularity"); snprintf(n->lang, sizeof n->lang, "%s", jstr(d, "original_language"));
  const char *rd = jstr(d, tv ? "first_air_date" : "release_date"); snprintf(n->rel, sizeof n->rel, "%s", rd); n->year = (short)atoi(rd);
  if (tv) { const cJSON *rt = cJSON_GetObjectItemCaseSensitive(d, "episode_run_time"); n->runtime = cJSON_IsArray(rt) && cJSON_GetArraySize(rt) ? (short)cJSON_GetArrayItem(rt, 0)->valueint : 0; }
  else n->runtime = (short)jnum(d, "runtime");
  { const cJSON *c = cJSON_GetObjectItemCaseSensitive(d, "belongs_to_collection"); n->coll = cJSON_IsObject(c) ? (int)jnum(c, "id") : 0; }
  { const cJSON *gs = cJSON_GetObjectItemCaseSensitive(d, "genres"), *e; n->ng = 0; cJSON_ArrayForEach(e, gs) if (n->ng < 6) n->gen[n->ng++] = (unsigned short)jnum(e, "id"); }
  { const cJSON *k = cJSON_GetObjectItemCaseSensitive(d, "keywords"), *l = cJSON_GetObjectItemCaseSensitive(k, tv ? "results" : "keywords"), *e; n->nkw = 0; cJSON_ArrayForEach(e, l) if (n->nkw < TG_KW) n->kw[n->nkw++] = (int)jnum(e, "id"); }
  { const char *im = jstr(d, "imdb_id"); if (!*im) im = jstr(cJSON_GetObjectItemCaseSensitive(d, "external_ids"), "imdb_id"); if (!strncmp(im, "tt", 2) && strlen(im) < 16) { snprintf(n->imdb, sizeof n->imdb, "%s", im); find_put(g, im, code); } }
  int recs[TG_REC], nr = 0; const cJSON *rl = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(d, "recommendations"), "results"), *e;
  cJSON_ArrayForEach(e, rl) { if (nr >= TG_REC) break; int id = (int)jnum(e, "id"); if (id <= 0) continue; const char *mt = jstr(e, "media_type"); int rtv = *mt ? !strcmp(mt, "tv") : tv; int rc = id * 2 + rtv; if (rc == code) continue;
    TgNode *s = tg_add(g, rc); n = tg_get(g, code); /* (the array may have moved) */ if (!s) continue; stub_from(s, e, rtv); recs[nr++] = rc; }
  n = tg_get(g, code); memcpy(n->rec, recs, sizeof(int) * (size_t)nr); n->nrec = (unsigned char)nr; n->expanded = 1; n->at = now; n->used = now; if (adult) { n->votes = -1; n->imdb[0] = 0; } return 1; }

/* the file: {"v":1,"n":[[code,imdb,name,poster,back,ov,vote,votes,pop,year,runtime,lang,coll,rel,exp,at,used,[gen],[kw],[rec]]...],"f":[[imdb,code]...]} */
static cJSON *iarr(const int *a, int n) { cJSON *x = cJSON_CreateArray(); for (int i = 0; i < n; i++) cJSON_AddItemToArray(x, cJSON_CreateNumber(a[i])); return x; }
static cJSON *node_json(const TgNode *n, int full) {
  cJSON *a = cJSON_CreateArray(); cJSON_AddItemToArray(a, cJSON_CreateNumber(n->code)); cJSON_AddItemToArray(a, cJSON_CreateString(n->imdb)); cJSON_AddItemToArray(a, cJSON_CreateString(n->name ? n->name : ""));
  cJSON_AddItemToArray(a, cJSON_CreateString(n->poster ? n->poster : "")); cJSON_AddItemToArray(a, cJSON_CreateString(full && n->back ? n->back : "")); cJSON_AddItemToArray(a, cJSON_CreateString(full && n->ov ? n->ov : ""));
  cJSON_AddItemToArray(a, cJSON_CreateNumber(roundf(n->vote * 10) / 10)); cJSON_AddItemToArray(a, cJSON_CreateNumber(n->votes)); cJSON_AddItemToArray(a, cJSON_CreateNumber(roundf(n->pop * 10) / 10));
  cJSON_AddItemToArray(a, cJSON_CreateNumber(n->year)); cJSON_AddItemToArray(a, cJSON_CreateNumber(n->runtime)); cJSON_AddItemToArray(a, cJSON_CreateString(n->lang)); cJSON_AddItemToArray(a, cJSON_CreateNumber(n->coll));
  cJSON_AddItemToArray(a, cJSON_CreateString(n->rel)); cJSON_AddItemToArray(a, cJSON_CreateNumber(full ? n->expanded : 0)); cJSON_AddItemToArray(a, cJSON_CreateNumber(full ? n->at : 0)); cJSON_AddItemToArray(a, cJSON_CreateNumber(n->used));
  int gi[6]; for (int i = 0; i < n->ng; i++) gi[i] = n->gen[i]; cJSON_AddItemToArray(a, iarr(gi, n->ng)); cJSON_AddItemToArray(a, iarr(n->kw, full ? n->nkw : 0)); cJSON_AddItemToArray(a, iarr(n->rec, full ? n->nrec : 0)); return a; }
static int by_used(const void *a, const void *b) { const TgNode *x = *(TgNode *const *)a, *y = *(TgNode *const *)b; return x->used < y->used ? 1 : x->used > y->used ? -1 : 0; }
cJSON *tg_save(TgGraph *g, int factsMax) {
  cJSON *j = cJSON_CreateObject(); cJSON_AddNumberToObject(j, "v", 1); cJSON *na = cJSON_AddArrayToObject(j, "n"), *fa = cJSON_AddArrayToObject(j, "f");
  TgNode **ex = malloc(sizeof(TgNode *) * (size_t)(g->nn + 1)); int ne = 0; for (int i = 0; i < g->nn; i++) if (g->n[i].expanded) ex[ne++] = &g->n[i];
  qsort(ex, (size_t)ne, sizeof *ex, by_used); if (ne > factsMax) ne = factsMax;
  /* the stubs the kept facts point to (at most four per kept fact, the ones most pointed to first: they are what a walk reaches) */
  unsigned char *keep = calloc((size_t)g->nn + 1, 1); for (int i = 0; i < ne; i++) keep[ex[i] - g->n] = 2;
  int ns = 0, maxStubs = factsMax * 4; for (int r = 0; r < TG_REC && ns < maxStubs; r++) for (int i = 0; i < ne && ns < maxStubs; i++) if (r < ex[i]->nrec) { int k = idx_of(g, ex[i]->rec[r]); if (k >= 0 && !keep[k]) { keep[k] = 1; ns++; } }
  for (int i = 0; i < g->nn; i++) if (keep[i]) cJSON_AddItemToArray(na, node_json(&g->n[i], keep[i] == 2));
  for (int i = 0; i < g->nf; i++) { int k = idx_of(g, g->f[i].code); if (k >= 0 && !keep[k]) continue; cJSON *a = cJSON_CreateArray(); cJSON_AddItemToArray(a, cJSON_CreateString(g->f[i].imdb)); cJSON_AddItemToArray(a, cJSON_CreateNumber(g->f[i].code)); cJSON_AddItemToArray(fa, a); }
  free(keep); free(ex); return j; }
void tg_load(TgGraph *g, const cJSON *j) {
  const cJSON *na = cJSON_GetObjectItemCaseSensitive(j, "n"), *e; if (!cJSON_IsArray(na)) return;
  cJSON_ArrayForEach(e, na) { if (cJSON_GetArraySize(e) < 20) continue; int code = cJSON_GetArrayItem(e, 0)->valueint; TgNode *n = tg_add(g, code); if (!n) break;
    #define S(i) (cJSON_IsString(cJSON_GetArrayItem(e, i)) ? cJSON_GetArrayItem(e, i)->valuestring : "")
    #define N(i) (cJSON_IsNumber(cJSON_GetArrayItem(e, i)) ? cJSON_GetArrayItem(e, i)->valuedouble : 0)
    snprintf(n->imdb, sizeof n->imdb, "%s", S(1)); put_str(&n->name, S(2)); put_str(&n->poster, S(3)); put_str(&n->back, S(4)); put_str(&n->ov, S(5));
    n->vote = (float)N(6); n->votes = (int)N(7); n->pop = (float)N(8); n->year = (short)N(9); n->runtime = (short)N(10); snprintf(n->lang, sizeof n->lang, "%s", S(11)); n->coll = (int)N(12); snprintf(n->rel, sizeof n->rel, "%s", S(13));
    n->expanded = (unsigned char)N(14); n->at = N(15); n->used = N(16);
    const cJSON *x; int k = 0; n->ng = 0; cJSON_ArrayForEach(x, cJSON_GetArrayItem(e, 17)) if (k++ < 6) n->gen[n->ng++] = (unsigned short)x->valueint;
    n->nkw = 0; cJSON_ArrayForEach(x, cJSON_GetArrayItem(e, 18)) if (n->nkw < TG_KW) n->kw[n->nkw++] = x->valueint;
    n->nrec = 0; cJSON_ArrayForEach(x, cJSON_GetArrayItem(e, 19)) if (n->nrec < TG_REC) n->rec[n->nrec++] = x->valueint;
    if (n->imdb[0]) find_put(g, n->imdb, code);
    #undef S
    #undef N
  }
  const cJSON *fa = cJSON_GetObjectItemCaseSensitive(j, "f"); cJSON_ArrayForEach(e, fa) if (cJSON_GetArraySize(e) >= 2 && cJSON_IsString(cJSON_GetArrayItem(e, 0))) find_put(g, cJSON_GetArrayItem(e, 0)->valuestring, cJSON_GetArrayItem(e, 1)->valueint); }

/* ---- the network: details asked a few at a time (atOnce), each answer taken into the graph on this thread ---- */
typedef struct { TgFetch fetch; void *ud; char path[200]; cJSON *ans; } FJob;
typedef struct { FJob *jobs; int n, next; pthread_mutex_t mu; volatile int *stop; } FPool;
static void *fworker(void *a) { FPool *p = a; for (;;) { pthread_mutex_lock(&p->mu); int i = p->next < p->n && !(p->stop && *p->stop) ? p->next++ : -1; pthread_mutex_unlock(&p->mu); if (i < 0) return NULL; p->jobs[i].ans = p->jobs[i].fetch(p->jobs[i].path, p->jobs[i].ud); } }
static void fetch_all(FJob *jobs, int n, int atOnce, volatile int *stop) {
  FPool p = { jobs, n, 0, PTHREAD_MUTEX_INITIALIZER, stop }; if (atOnce < 1) atOnce = 1; if (atOnce > 4) atOnce = 4;
  pthread_t th[4]; int nt = 0; for (int i = 1; i < atOnce && i < n; i++) if (!pthread_create(&th[nt], NULL, fworker, &p)) nt++;
  fworker(&p); for (int i = 0; i < nt; i++) pthread_join(th[i], NULL); }
static void details_path(int code, char *out, size_t cap) { snprintf(out, cap, "/%s/%d?append_to_response=recommendations,keywords,external_ids&language=en-US", code & 1 ? "tv" : "movie", code >> 1); }
/* the nodes asked for, expanded (facts older than 30 days asked again); how many requests */
static int expand(TgGraph *g, const int *codes, int n, const TgInput *in, TgFetch fetch, void *ud, volatile int *stop) {
  FJob *jobs = calloc((size_t)n + 1, sizeof *jobs); int *jc = calloc((size_t)n + 1, sizeof(int)), nj = 0;
  for (int i = 0; i < n; i++) { TgNode *x = tg_get(g, codes[i]); if (x && x->expanded && in->now - x->at < 30 * 86400.0) { x->used = in->now; continue; }
    int dup = 0; for (int k = 0; k < nj && !dup; k++) dup = jc[k] == codes[i]; if (dup) continue; /* (asked once, whatever the list repeats) */
    jobs[nj].fetch = fetch; jobs[nj].ud = ud; details_path(codes[i], jobs[nj].path, sizeof jobs[nj].path); jobs[nj].ans = NULL; jc[nj] = codes[i]; nj++; }
  if (nj) fetch_all(jobs, nj, in->atOnce, stop);
  for (int k = 0; k < nj; k++) if (jobs[k].ans) { tg_take_details(g, jc[k], jobs[k].ans, in->now); cJSON_Delete(jobs[k].ans); }
  free(jc); free(jobs); return nj; }
/* IMDb ids to codes (TMDB's find, kept for good) */
static int resolve(TgGraph *g, const TasteSeed *s, int n, TgFetch fetch, void *ud, volatile int *stop) {
  FJob *jobs = calloc((size_t)n + 1, sizeof *jobs); int nj = 0, at[256];
  for (int i = 0; i < n && nj < 256; i++) { if (tg_find(g, s[i].id) || strncmp(s[i].id, "tt", 2)) continue; jobs[nj].fetch = fetch; jobs[nj].ud = ud; snprintf(jobs[nj].path, sizeof jobs[nj].path, "/find/%s?external_source=imdb_id", s[i].id); at[nj++] = i; }
  if (nj) fetch_all(jobs, nj, 2, stop);
  for (int k = 0; k < nj; k++) { cJSON *j = jobs[k].ans; if (!j) continue; const cJSON *m = cJSON_GetObjectItemCaseSensitive(j, "movie_results"), *t = cJSON_GetObjectItemCaseSensitive(j, "tv_results");
    int code = 0; char want = s[at[k]].ty; if (want != 's' && cJSON_GetArraySize(m)) code = (int)jnum(cJSON_GetArrayItem(m, 0), "id") * 2; else if (cJSON_GetArraySize(t)) code = (int)jnum(cJSON_GetArrayItem(t, 0), "id") * 2 + 1; else if (cJSON_GetArraySize(m)) code = (int)jnum(cJSON_GetArrayItem(m, 0), "id") * 2;
    find_put(g, s[at[k]].id, code > 0 ? code : -1); cJSON_Delete(j); } /* (-1: TMDB does not know it; not asked again) */
  free(jobs); return nj; }

/* ---- the walk: personalised PageRank with a signed restart (loved titles pull, disliked ones push), mass leaving
   through a title whose own list is not known yet simply stops there ---- */
#define ALPHA 0.25f
static void walk(const TgGraph *g, const float *p, float *x, int iters) {
  float *y = malloc(sizeof(float) * (size_t)g->nn); memcpy(x, p, sizeof(float) * (size_t)g->nn);
  for (int it = 0; it < iters; it++) { for (int i = 0; i < g->nn; i++) y[i] = ALPHA * p[i];
    for (int u = 0; u < g->nn; u++) { const TgNode *n = &g->n[u]; if (!n->expanded || !n->nrec || x[u] == 0) continue; float W = 0; for (int r = 0; r < n->nrec; r++) W += fmaxf(0.05f, 1 - r / 40.0f);
      float m = (1 - ALPHA) * x[u] / W; for (int r = 0; r < n->nrec; r++) { int v = idx_of(g, n->rec[r]); if (v >= 0) y[v] += m * fmaxf(0.05f, 1 - r / 40.0f); } }
    memcpy(x, y, sizeof(float) * (size_t)g->nn); }
  free(y); }

/* ---- the profile's facts: which keywords, languages, genres and popularity its loved titles have ---- */
typedef struct { int *kw; float *kwW; int nk, ck; float langW[64]; char lang[64][4]; int nl; float genW[32]; int gid[32]; int ng; float popMed, posW; int topGen[3]; char topLang[4]; } Prof;
static float *kw_slot(Prof *P, int k, int add) { for (int i = 0; i < P->nk; i++) if (P->kw[i] == k) return &P->kwW[i]; if (!add) return NULL;
  if (P->nk == P->ck) { P->ck = P->ck ? P->ck * 2 : 256; P->kw = realloc(P->kw, sizeof(int) * (size_t)P->ck); P->kwW = realloc(P->kwW, sizeof(float) * (size_t)P->ck); } P->kw[P->nk] = k; P->kwW[P->nk] = 0; return &P->kwW[P->nk++]; }
static int cmpf(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return x < y ? -1 : x > y; }
/* a keyword's rarity across what the graph knows: a rare one shared with loved titles counts much more than "based on novel" */
typedef struct { int k, df; } Df;
typedef struct { Df *t; int n; } DfTable;
static int df_of(const DfTable *df, int k) { int lo = 0, hi = df->n - 1; while (lo <= hi) { int m = (lo + hi) / 2; if (df->t[m].k == k) return df->t[m].df; if (df->t[m].k < k) lo = m + 1; else hi = m - 1; } return 0; }
static int dfcmp(const void *a, const void *b) { const Df *x = a, *y = b; return x->k - y->k; }
static float idf(const DfTable *df, int k, int nexp) { return logf((nexp + 1.0f) / (df_of(df, k) + 1.0f)); }
static void make_df(const TgGraph *g, DfTable *df, int *nexp) {
  int cap = 0, n = 0; Df *all = NULL; *nexp = 0; df->t = NULL; df->n = 0;
  for (int i = 0; i < g->nn; i++) { const TgNode *x = &g->n[i]; if (!x->expanded) continue; (*nexp)++; for (int k = 0; k < x->nkw; k++) { if (n == cap) { int nc = cap ? cap * 2 : 1024; Df *na = realloc(all, sizeof(Df) * (size_t)nc); if (!na) break; all = na; cap = nc; } all[n].k = x->kw[k]; all[n].df = 1; n++; } }
  if (n > 0) qsort(all, (size_t)n, sizeof(Df), dfcmp);
  int m = 0; for (int i = 0; i < n; i++) { if (m && all[m - 1].k == all[i].k) all[m - 1].df++; else all[m++] = all[i]; }
  df->t = all; df->n = m; }
static void free_df(DfTable *df) { free(df->t); df->t = NULL; df->n = 0; }
static void prof_make(const TgGraph *g, const DfTable *df, const int *sc, const float *sw, int ns, Prof *P, int nexp) {
  memset(P, 0, sizeof *P); float pops[64]; int np = 0;
  for (int i = 0; i < ns; i++) { const TgNode *n = tg_get((TgGraph *)g, sc[i]); if (!n) continue; float w = sw[i];
    if (w > 0) { P->posW += w; if (np < 64 && n->pop > 0) pops[np++] = n->pop; }
    for (int k = 0; k < n->nkw; k++) { float *s = kw_slot(P, n->kw[k], 1); if (s) *s += (w > 0 ? w : 0.7f * w) * idf(df, n->kw[k], nexp); }
    if (w > 0 && n->lang[0]) { int l = 0; while (l < P->nl && strcmp(P->lang[l], n->lang)) l++; if (l == P->nl && l < 64) { snprintf(P->lang[l], 4, "%s", n->lang); P->langW[l] = 0; P->nl++; } if (l < 64) P->langW[l] += w; }
    if (w > 0) for (int q = 0; q < n->ng; q++) { int l = 0; while (l < P->ng && P->gid[l] != n->gen[q]) l++; if (l == P->ng && l < 32) { P->gid[l] = n->gen[q]; P->genW[l] = 0; P->ng++; } if (l < 32) P->genW[l] += w; } }
  if (np) { qsort(pops, (size_t)np, sizeof(float), cmpf); P->popMed = pops[np / 2]; }
  for (int t = 0; t < 3; t++) { int b = -1; for (int l = 0; l < P->ng; l++) { int used = 0; for (int q = 0; q < t; q++) used |= P->topGen[q] == P->gid[l]; if (!used && (b < 0 || P->genW[l] > P->genW[b])) b = l; } P->topGen[t] = b >= 0 ? P->gid[b] : 0; }
  { int b = -1; for (int l = 0; l < P->nl; l++) if (b < 0 || P->langW[l] > P->langW[b]) b = l; if (b >= 0) snprintf(P->topLang, 4, "%s", P->lang[b]); } }
static void prof_free(Prof *P) { free(P->kw); free(P->kwW); }
/* the facts re-rank: keywords (rarity-weighted), the profile's languages, how popular its titles usually are, rating */
static int has_num(const int *a, int n, int x) { int lo = 0, hi = n - 1; while (lo <= hi) { int m = (lo + hi) / 2; if (a[m] == x) return 1; if (a[m] < x) lo = m + 1; else hi = m - 1; } return 0; }
static float award_lift(const TgInput *in, const TgNode *n) { if (!n->imdb[0]) return 0; int x = atoi(n->imdb + 2); return has_num(in->awW, in->nawW, x) ? 0.06f : has_num(in->awN, in->nawN, x) ? 0.03f : 0; }
static float facts_score(const DfTable *df, const TgNode *n, const Prof *P, const TgInput *in, int nexp) {
  float kw = 0, kn = 0; for (int k = 0; k < n->nkw; k++) { float *s = kw_slot((Prof *)P, n->kw[k], 0); if (s) kw += *s; kn += idf(df, n->kw[k], nexp); }
  kw = kn > 0 && P->posW > 0 ? kw / (P->posW * sqrtf(kn + 1)) : 0; if (kw > 1) kw = 1; if (kw < -1) kw = -1;
  float lang = 0; for (int l = 0; l < P->nl; l++) if (!strcmp(P->lang[l], n->lang) && P->posW > 0) lang = P->langW[l] / P->posW;
  for (int l = 0; l < in->nlangs; l++) if (!strcmp(in->langs[l], n->lang)) lang += 0.25f;
  float pop = 0; if (P->popMed > 0 && n->pop > 0) { float r = logf(n->pop / P->popMed); pop = -fminf(fabsf(r), 3) / 3; } /* (near this profile's usual: none taken away) */
  float gen = 0; for (int q = 0; q < n->ng; q++) for (int l = 0; l < P->ng; l++) if (P->gid[l] == n->gen[q] && P->posW > 0) gen += P->genW[l] / P->posW / (n->ng ? n->ng : 1);
  float rate = n->votes > 0 ? (n->vote - 6.5f) / 3 : 0;
  return 0.40f * kw + 0.15f * fminf(lang, 1.2f) + 0.10f * pop + 0.20f * fminf(gen, 1) + 0.15f * rate + award_lift(in, n); }
/* small lifts from what the app knows of the moment: length for this hour, the season of the year, a collection's new
   part (before the new one), and the quiet signals */
static float moment_lift(const TgGraph *g, const TgNode *n, const TgInput *in) {
  float l = 0;
  if (in->prefMin > 0 && n->runtime > 0) { float r = n->runtime, d = fabsf(r - in->prefMin) / in->prefMin; l += 0.08f * (1 - fminf(d, 1.5f)); }
  int horror = 0, xmas = 0; for (int q = 0; q < n->ng; q++) horror |= n->gen[q] == 27 || n->gen[q] == 9648; for (int k = 0; k < n->nkw; k++) xmas |= n->kw[k] == 207317 || n->kw[k] == 65;
  if (((in->month == 10 && in->mday >= 10) || (in->month == 11 && in->mday <= 2)) && horror) l += 0.06f;
  if (((in->month == 12 && in->mday >= 1) || (in->month == 1 && in->mday <= 2)) && xmas) l += 0.12f;
  if (n->coll) for (int i = 0; i < g->nn; i++) { const TgNode *o = &g->n[i]; if (o == n || o->coll != n->coll || !o->rel[0]) continue; int y = atoi(o->rel); if (y >= 2000 && o->year > n->year) { /* a later part: just out or coming */
      int mo = atoi(o->rel + 5); double t = ((y - 1970) * 365.25 + (mo - 1) * 30.4) * 86400.0; if (t > in->now - 60 * 86400.0) { l += 0.2f; break; } } }
  for (int q = 0; q < in->nquiet; q++) if (n->imdb[0] && !strcmp(in->quiet[q].id, n->imdb)) l += 0.12f * in->quiet[q].w;
  return l; }

/* ---- the picks ---- */
typedef struct { int i; float s; } Cand;
static int cand_cmp(const void *a, const void *b) { const Cand *x = a, *y = b; return x->s < y->s ? 1 : x->s > y->s ? -1 : x->i - y->i; }
static int excluded(const TgInput *in, const char *imdb) { for (int i = 0; i < in->nexcl; i++) if (!strcmp(in->excl[i], imdb)) return 1; return 0; }
static double rel_t(const TgNode *n) { struct tm r; memset(&r, 0, sizeof r); if (!n->rel[0] || sscanf(n->rel, "%d-%d-%d", &r.tm_year, &r.tm_mon, &r.tm_mday) < 3) return 0; r.tm_year -= 1900; r.tm_mon--; return (double)timegm(&r); }
/* a title fit to be shown at all: out already (a film's or a series' first date), named, with a poster, not adult,
   and not a talk, news, reality or soap show unless this profile watches that kind */
static int showable(const TgNode *n, const TgInput *in, const float *genW, const int *genId, int ng) {
  if (n->votes < 0 || !n->name || !n->name[0] || !n->poster || !n->poster[0]) return 0;
  double rt = rel_t(n); if (!rt || (in->now > 0 && rt > in->now)) return 0;
  for (int q = 0; q < n->ng; q++) { int gq = n->gen[q]; if (gq == 10763 || gq == 10767 || gq == 10764 || gq == 10766) { int w = 0; for (int l = 0; l < ng; l++) if (genId[l] == gq && genW[l] > 0) w = 1; if (!w) return 0; } }
  return 1; }
static int prefilter(const TgNode *n) { return n->votes >= ((n->code & 1) ? 30 : 50) && n->vote >= 6.0f; }
static float jacc(const TgNode *a, const TgNode *b) { if (!a->nkw || !b->nkw) return 0; int c = 0; for (int i = 0; i < a->nkw; i++) for (int k = 0; k < b->nkw; k++) c += a->kw[i] == b->kw[k]; return (float)c / (a->nkw + b->nkw - c); }
/* variety: one per film series, no two near the same set of keywords side by side, every fifth place something a little
   different (well rated, outside this profile's usual language or genres) */
static int variety(const TgGraph *g, Cand *c, int nc, const Prof *P, TgPick *out, int max) {
  int n = 0; unsigned char *used = calloc((size_t)nc + 1, 1); int colls[128], ncoll = 0;
  while (n < max) { int pick = -1, diff = (n % 5) == 4 && n > 0;
    for (int pass = 0; pass < 2 && pick < 0; pass++) for (int k = 0; k < nc && pick < 0; k++) { if (used[k]) continue; const TgNode *x = &g->n[c[k].i];
      int dup = 0; for (int q = 0; q < ncoll && !dup && x->coll; q++) dup = colls[q] == x->coll; if (dup) { used[k] = 1; continue; }
      int near = 0; for (int q = n - 1; q >= 0 && q >= n - 3 && !near; q--) { const TgNode *y = tg_get((TgGraph *)g, out[q].code); near = y && jacc(x, y) > 0.55f; }
      if (near && pass == 0) continue;
      if (diff && pass == 0) { int usual = !strcmp(x->lang, P->topLang); int gin = 0; for (int q = 0; q < x->ng; q++) for (int t = 0; t < 3; t++) gin |= P->topGen[t] && x->gen[q] == P->topGen[t]; if (x->vote < 7.0f || (usual && gin)) continue; }
      pick = k; }
    if (pick < 0) break; used[pick] = 1; const TgNode *x = &g->n[c[pick].i]; if (x->coll && ncoll < 128) colls[ncoll++] = x->coll; out[n].code = x->code; out[n].score = c[pick].s; n++; }
  free(used); return n; }

/* the seeds as codes and weights (decayed by how recent each is: x0.97 per step), the 20 strongest positive and the 4
   most negative (the device's budget may say fewer) */
static int seeds_make(TgGraph *g, const TgInput *in, int *sc, float *sw, int *npos, double *st) {
  int ns = 0; TasteSeed *s = malloc(sizeof(TasteSeed) * (size_t)(in->nseeds + 1)); memcpy(s, in->seeds, sizeof(TasteSeed) * (size_t)in->nseeds);
  for (int i = 0; i < in->nseeds; i++) for (int k = i + 1; k < in->nseeds; k++) if (s[k].t > s[i].t) { TasteSeed t = s[i]; s[i] = s[k]; s[k] = t; }
  float *dw = malloc(sizeof(float) * (size_t)(in->nseeds + 1)); for (int i = 0; i < in->nseeds; i++) dw[i] = s[i].w * powf(0.97f, (float)i);
  int maxPos = in->seedsMax > 0 ? in->seedsMax : 20, np = 0, nn = 0;
  for (int pass = 0; pass < 2; pass++) for (int t = 0; t < in->nseeds; t++) { /* pass 0: the positive, strongest first; 1: the negative */
      int b = -1; for (int i = 0; i < in->nseeds; i++) { if (!dw[i] || (pass == 0 ? dw[i] <= 0 : dw[i] >= 0)) continue; if (b < 0 || fabsf(dw[i]) > fabsf(dw[b])) b = i; } if (b < 0) break;
      int code = tg_find(g, s[b].id); if (code > 0 && (pass == 0 ? np < maxPos : nn < 4)) { sc[ns] = code; sw[ns] = dw[b]; if (st) st[ns] = s[b].t; ns++; if (pass == 0) np++; else nn++; } dw[b] = 0; }
  free(dw); free(s); *npos = np; return ns; }

/* the fork-style baseline and ours share everything but how the candidates are scored: a one-hop tally of each seed's
   list (baseline) or the walk with several paths (ours) */
static int score_and_pick(TgGraph *g, const TgInput *in, const int *sc, const float *sw, int ns, int ours, TgPick *out, int max, int *nexpOut) {
  float *p = calloc((size_t)g->nn + 1, sizeof(float)), *x = calloc((size_t)g->nn + 1, sizeof(float)); unsigned *mask = calloc((size_t)g->nn + 1, sizeof(unsigned)); float tot = 0;
  for (int i = 0; i < ns; i++) tot += fabsf(sw[i]); if (tot <= 0) tot = 1;
  int pi = 0; for (int i = 0; i < ns; i++) { int k = idx_of(g, sc[i]); if (k < 0) continue; p[k] += sw[i] / tot; if (sw[i] > 0 && pi < 32) mask[k] |= 1u << pi++; }
  float *tl = NULL; float tmx = 0; /* ours: the walk and the one-step tally together (the walk finds what several paths reach, the tally keeps close to what was loved) */
  if (ours) { tl = calloc((size_t)g->nn + 1, sizeof(float)); for (int i = 0; i < ns; i++) { const TgNode *s0 = tg_get(g, sc[i]); if (!s0) continue; for (int r = 0; r < s0->nrec; r++) { int v = idx_of(g, s0->rec[r]); if (v >= 0) tl[v] += sw[i] * fmaxf(0.05f, 1 - r / 40.0f); } }
    for (int v = 0; v < g->nn; v++) if (!p[v] && tl[v] > tmx) tmx = tl[v]; }
  if (ours) { walk(g, p, x, 18);
    for (int hop = 0; hop < 2; hop++) for (int u = 0; u < g->nn; u++) { if (!mask[u] || !g->n[u].expanded) continue; for (int r = 0; r < g->n[u].nrec; r++) { int v = idx_of(g, g->n[u].rec[r]); if (v >= 0) mask[v] |= mask[u]; } } }
  else for (int i = 0; i < ns; i++) { const TgNode *s = tg_get(g, sc[i]); if (!s) continue; for (int r = 0; r < s->nrec; r++) { int v = idx_of(g, s->rec[r]); if (v >= 0) x[v] += sw[i] * fmaxf(0.05f, 1 - r / 40.0f); } }
  int nexp = 0; DfTable df; make_df(g, &df, &nexp); if (nexpOut) *nexpOut = nexp; Prof P; prof_make(g, &df, sc, sw, ns, &P, nexp);
  int *dislikedColl = calloc((size_t)ns + 1, sizeof(int)), nd = 0; for (int i = 0; i < ns; i++) if (sw[i] < 0) { const TgNode *s = tg_get(g, sc[i]); if (s && s->coll) dislikedColl[nd++] = s->coll; }
  Cand *c = malloc(sizeof(Cand) * (size_t)(g->nn + 1)); int nc = 0; float mx = 0;
  for (int v = 0; v < g->nn; v++) if (x[v] > mx && !p[v]) mx = x[v];
  unsigned char *rec = calloc((size_t)g->nn + 1, 1); for (int i = 0; i < in->nrecent; i++) { int k = idx_of(g, in->recent[i]); if (k >= 0) rec[k] = 1; } float maxPop = 1; for (int v = 0; v < g->nn; v++) if (rec[v] && g->n[v].pop > maxPop) maxPop = g->n[v].pop;
  unsigned char *onl = NULL; if (in->only) { onl = calloc((size_t)g->nn + 1, 1); for (int i = 0; i < in->nonly; i++) { int k = idx_of(g, in->only[i]); if (k >= 0) onl[k] = 1; } }
  for (int v = 0; v < g->nn; v++) { TgNode *n = &g->n[v]; if (p[v] || (x[v] <= 0 && !(ours && rec[v])) || !n->expanded || !n->imdb[0] || !(prefilter(n) || (ours && rec[v] && n->vote >= 6.0f && n->votes >= ((n->code & 1) ? 25 : 40))) || excluded(in, n->imdb) || (onl && !onl[v] && !(ours && rec[v])) || !showable(n, in, P.genW, P.gid, P.ng)) continue;
    int bad = 0; for (int q = 0; q < nd && !bad; q++) bad = n->coll && n->coll == dislikedColl[q]; if (bad) continue;
    float base = mx > 0 ? x[v] / mx : 0; if (ours && tmx > 0) base = 0.5f * base + 0.5f * fmaxf(tl[v], 0) / tmx;
    if (ours) { int cover = __builtin_popcount(mask[v]); if (cover > 1) base *= 1 + 0.3f * (fminf((float)cover, 5) - 1); if (P.popMed > 0 && n->pop > 0) base *= fminf(1.15f, fmaxf(0.75f, powf(P.popMed / n->pop, 0.12f))); }
    float s = (ours ? 0.55f : 0.6f) * fminf(base, 2.2f) + facts_score(&df, n, &P, in, nexp); if (ours) s += moment_lift(g, n, in);
    if (ours && rec[v]) s += (0.3f + 3.0f * in->appetite) * logf(1 + n->pop) / logf(1 + maxPop); /* (new and talked about, as much as this profile goes for what is new) */
    c[nc].i = v; c[nc].s = s; nc++; }
  qsort(c, (size_t)nc, sizeof(Cand), cand_cmp); if (!ours && nc > 200) nc = 200;
  int n = variety(g, c, nc, &P, out, max);
  free(tl); free(rec); free(onl); free(c); free(dislikedColl); prof_free(&P); free_df(&df); free(p); free(x); free(mask); return n; }

/* the candidates worth a request (their own facts and IMDb id), best first: the walk's best and the one-step tally's
   best taken in turn (the walk finds what several paths reach, the tally keeps close to what was loved) */
static int frontier(TgGraph *g, const int *sc, const float *sw, int ns, int *out, int max, const TgInput *in) {
  float *p = calloc((size_t)g->nn + 1, sizeof(float)), *x = calloc((size_t)g->nn + 1, sizeof(float)), *t = calloc((size_t)g->nn + 1, sizeof(float)); float tot = 0; for (int i = 0; i < ns; i++) tot += fabsf(sw[i]); if (tot <= 0) tot = 1;
  for (int i = 0; i < ns; i++) { int k = idx_of(g, sc[i]); if (k >= 0) p[k] += sw[i] / tot; const TgNode *s0 = tg_get(g, sc[i]); if (!s0) continue; for (int r = 0; r < s0->nrec; r++) { int v = idx_of(g, s0->rec[r]); if (v >= 0) t[v] += sw[i] * fmaxf(0.05f, 1 - r / 40.0f); } }
  walk(g, p, x, 12);
  Cand *c = malloc(sizeof(Cand) * (size_t)(g->nn + 1)), *d = malloc(sizeof(Cand) * (size_t)(g->nn + 1)); int nc = 0, nd = 0;
  for (int v = 0; v < g->nn; v++) { TgNode *n = &g->n[v]; if (p[v] || !prefilter(n)) continue; if (n->expanded && in->now - n->at < 30 * 86400.0 && (!n->imdb[0] || excluded(in, n->imdb))) continue;
    if (x[v] > 0) { c[nc].i = v; c[nc].s = x[v]; nc++; } if (t[v] > 0) { d[nd].i = v; d[nd].s = t[v]; nd++; } }
  qsort(c, (size_t)nc, sizeof(Cand), cand_cmp); qsort(d, (size_t)nd, sizeof(Cand), cand_cmp);
  int n = 0, a = 0, b = 0; unsigned char *taken = calloc((size_t)g->nn + 1, 1);
  while (n < max && (a < nc || b < nd)) { for (int side = 0; side < 2 && n < max; side++) { Cand *L = side ? d : c; int *k = side ? &b : &a, lim = side ? nd : nc;
      while (*k < lim && taken[L[*k].i]) (*k)++; if (*k < lim) { taken[L[*k].i] = 1; out[n++] = g->n[L[*k].i].code; (*k)++; } } }
  free(taken); free(c); free(d); free(p); free(x); free(t); return n; }

static int build_core(TgGraph *g, const TgInput *in, TgFetch fetch, void *ud, TgOut *out, volatile int *stop, int ours) {
  int sc[64]; float sw[64]; double st[64]; int npos = 0;
  if (fetch) out->requests += resolve(g, in->seeds, in->nseeds < 120 ? in->nseeds : 120, fetch, ud, stop);
  int ns = seeds_make(g, in, sc, sw, &npos, st); out->seeds = ns; out->positive = npos;
  if (fetch && ns) out->requests += expand(g, sc, ns, in, fetch, ud, stop);
  if (in->nx > 0) { /* Trakt's related titles: their facts, then each a link from the loved title it came with */
    int *xc = malloc(sizeof(int) * (size_t)in->nx), n = 0; for (int i = 0; i < in->nx; i++) xc[n++] = in->xcode[i]; if (fetch) out->requests += expand(g, xc, n, in, fetch, ud, stop); free(xc);
    for (int i = 0; i < in->nx; i++) { int sc0 = tg_find(g, in->xid[i]); TgNode *s0 = sc0 > 0 ? tg_get(g, sc0) : NULL; TgNode *x = tg_get(g, in->xcode[i]); if (!s0 || !s0->expanded || !x || !x->expanded) continue;
      int dup = 0; for (int r = 0; r < s0->nrec && !dup; r++) dup = s0->rec[r] == in->xcode[i]; if (dup) continue; if (s0->nrec < TG_REC) s0->rec[s0->nrec++] = in->xcode[i]; else s0->rec[TG_REC - 1 - (i % 5)] = in->xcode[i]; } }
  out->cold = npos < 3;
  if (out->cold && fetch && !(stop && *stop)) { /* the cold start: the titles of the week, the best rated first, as restart weight beside the few seeds there are */
    FJob j = { fetch, ud, "/trending/all/week?language=en-US", NULL }; fetch_all(&j, 1, 1, stop); out->requests++;
    if (j.ans) { const cJSON *r = cJSON_GetObjectItemCaseSensitive(j.ans, "results"), *e; int codes[20], nc2 = 0;
      cJSON_ArrayForEach(e, r) { const char *mt = jstr(e, "media_type"); if (strcmp(mt, "movie") && strcmp(mt, "tv")) continue; int code = (int)jnum(e, "id") * 2 + !strcmp(mt, "tv"); TgNode *s = tg_add(g, code); if (!s) continue; stub_from(s, e, code & 1); if (prefilter(s) && nc2 < 20) codes[nc2++] = code; }
      cJSON_Delete(j.ans); out->requests += expand(g, codes, nc2, in, fetch, ud, stop);
      for (int i = 0; i < nc2 && ns < 64; i++) { TgNode *s = tg_get(g, codes[i]); if (!s || !s->imdb[0] || excluded(in, s->imdb)) continue; sc[ns] = codes[i]; sw[ns] = 0.25f * (s->vote / 10); st[ns] = 0; ns++; } } }
  if (fetch && !(stop && *stop)) { int fr[200], budget = in->rerank > 0 ? in->rerank : 100, nf = frontier(g, sc, sw, ns, fr, budget, in); out->requests += expand(g, fr, nf, in, fetch, ud, stop); }
  TgInput in2 = *in; { float a = 0, w = 0; for (int i = 0; i < ns; i++) { if (sw[i] <= 0 || !st[i]) continue; TgNode *n = tg_get(g, sc[i]); if (!n || !n->rel[0]) continue; struct tm r; memset(&r, 0, sizeof r);
      if (sscanf(n->rel, "%d-%d-%d", &r.tm_year, &r.tm_mon, &r.tm_mday) < 3) continue; r.tm_year -= 1900; r.tm_mon--; double rt = (double)timegm(&r); w += 1; if (st[i] - rt < 200 * 86400.0) a += 1; } /* (a series: its first air date; a new season comes later still) */
    in2.appetite = w >= 3 ? a / w : 0.25f; }
  int recent[80], nrec = 0; (void)0; if (ours && fetch && !(stop && *stop)) { int rq = 0; nrec = tg_recent(g, in, fetch, ud, recent, 80, &rq, stop); out->requests += rq; in2.recent = recent; in2.nrecent = nrec; }
  if (!fetch && in->recent) { in2.recent = in->recent; in2.nrecent = in->nrecent; }
  out->n = score_and_pick(g, &in2, sc, sw, ns, ours, out->p, 120, NULL);
  if (out->cold) for (int i = 0; i < out->n; i++) { TgNode *n = tg_get(g, out->p[i].code); if (n) out->p[i].score += 0.02f * n->vote; } /* (cold: the best rated lean up a little) */
  if (in->extras && ours && !(stop && *stop)) {
    /* Because you watched: the two most recent finished favourites, their own lists, filtered */
    int b = 0; for (int i = 0; i < ns && b < 2; i++) { if (sw[i] < 1.5f) continue; out->because[b] = sc[i]; TgNode *s = tg_get(g, sc[i]); int k = 0;
      for (int r = 0; s && r < s->nrec && k < 40; r++) { TgNode *v = tg_get(g, s->rec[r]); if (!v || !v->expanded || !v->imdb[0] || !prefilter(v) || excluded(in, v->imdb) || !showable(v, in, NULL, NULL, 0)) continue; out->lst[b][k].code = v->code; out->lst[b][k].score = 1 - r / 40.0f; k++; }
      out->nl[b] = k; b++; }
    /* Hidden gems: well rated, little known, in this profile's genres (films 150-5,000 votes, series 75-2,000, 7.2 and up); New for you:
       the last nine months, in its genres; both re-ranked by its facts */
    if (fetch && npos >= 3) { Prof P; DfTable df; int nexp = 0; make_df(g, &df, &nexp); prof_make(g, &df, sc, sw, ns, &P, nexp); char gl[64] = ""; for (int t = 0; t < 3 && P.topGen[t]; t++) snprintf(gl + strlen(gl), sizeof gl - strlen(gl), "%s%d", t ? "%7C" : "", P.topGen[t]);
      long d9 = (long)(in->now - 274 * 86400.0); int yy = 1970 + (int)(d9 / 31557600L), mm = 1 + (int)((d9 % 31557600L) / 2629800L); if (mm > 12) mm = 12;
      FJob q[4]; memset(q, 0, sizeof q); for (int i = 0; i < 4; i++) { q[i].fetch = fetch; q[i].ud = ud; }
      snprintf(q[0].path, sizeof q[0].path, "/discover/movie?with_genres=%s&vote_average.gte=7.2&vote_count.gte=150&vote_count.lte=5000&sort_by=vote_average.desc", gl);
      snprintf(q[1].path, sizeof q[1].path, "/discover/tv?with_genres=%s&vote_average.gte=7.2&vote_count.gte=75&vote_count.lte=2000&sort_by=vote_average.desc", gl);
      snprintf(q[2].path, sizeof q[2].path, "/discover/movie?with_genres=%s&primary_release_date.gte=%04d-%02d-01&vote_count.gte=30&sort_by=popularity.desc", gl, yy, mm);
      snprintf(q[3].path, sizeof q[3].path, "/discover/tv?with_genres=%s&first_air_date.gte=%04d-%02d-01&vote_count.gte=20&sort_by=popularity.desc", gl, yy, mm);
      fetch_all(q, 4, in->atOnce, stop); out->requests += 4;
      for (int L = 0; L < 2; L++) { int codes[40], nc2 = 0;
        for (int h = 0; h < 2; h++) { cJSON *a = q[L * 2 + h].ans; const cJSON *e; cJSON_ArrayForEach(e, cJSON_GetObjectItemCaseSensitive(a, "results")) { if (nc2 >= 24) break; int code = (int)jnum(e, "id") * 2 + h; TgNode *s = tg_add(g, code); if (!s) continue; stub_from(s, e, h); codes[nc2++] = code; } }
        out->requests += expand(g, codes, nc2 < 16 ? nc2 : 16, in, fetch, ud, stop);
        Cand c[40]; int k = 0; for (int i = 0; i < nc2; i++) { TgNode *v = tg_get(g, codes[i]); if (!v || !v->expanded || !v->imdb[0] || excluded(in, v->imdb) || !showable(v, in, P.genW, P.gid, P.ng) || v->vote < 6.0f) continue; c[k].i = (int)(v - g->n); c[k].s = facts_score(&df, v, &P, in, nexp); k++; }
        qsort(c, (size_t)k, sizeof(Cand), cand_cmp); for (int i = 0; i < k && i < 40; i++) { out->lst[2 + L][i].code = g->n[c[i].i].code; out->lst[2 + L][i].score = c[i].s; } out->nl[2 + L] = k < 40 ? k : 40; }
      for (int i = 0; i < 4; i++) cJSON_Delete(q[i].ans); prof_free(&P); free_df(&df); } }
  return out->n > 0; }
int tg_build(TgGraph *g, const TgInput *in, TgFetch fetch, void *ud, TgOut *out, volatile int *stop) { memset(out, 0, sizeof *out); return build_core(g, in, fetch, ud, out, stop, 1); }
/* the baseline, for the tests: the same seeds and facts, a one-hop tally in place of the walk, no moment */
int tg_build_baseline(TgGraph *g, const TgInput *in, TgFetch fetch, void *ud, TgOut *out, volatile int *stop) { memset(out, 0, sizeof *out); return build_core(g, in, fetch, ud, out, stop, 0); }

int tg_similar(TgGraph *g, int code, int code2, const TgInput *in, TgFetch fetch, void *ud, TgPick *out, int max, volatile int *stop) {
  int roots[2] = { code, code2 }, nr = code2 > 0 ? 2 : 1;
  if (fetch) expand(g, roots, nr, in, fetch, ud, stop);
  /* two steps out: the root's own list expanded (cached facts cost nothing), so titles several paths reach are known */
  int fr[TG_REC * 2], nf = 0; for (int r = 0; r < nr; r++) { TgNode *n = tg_get(g, roots[r]); for (int k = 0; n && k < n->nrec && nf < TG_REC * 2; k++) fr[nf++] = n->rec[k]; }
  if (fetch && !(stop && *stop)) expand(g, fr, nf, in, fetch, ud, stop);
  int sc[2 + 64]; float sw[2 + 64]; int ns = 0; for (int r = 0; r < nr; r++) { sc[ns] = roots[r]; sw[ns] = 3; ns++; }
  for (int i = 0; i < in->nseeds && ns < 66; i++) { int c = tg_find(g, in->seeds[i].id); if (c <= 0 || c == code || c == code2) continue; if (in->seeds[i].w <= -2.5f) { sc[ns] = c; sw[ns] = -1.5f; ns++; } } /* (Not for me pushes its neighbourhood down here too) */
  float *p = calloc((size_t)g->nn + 1, sizeof(float)), *x = calloc((size_t)g->nn + 1, sizeof(float)); unsigned *mask = calloc((size_t)g->nn + 1, sizeof(unsigned));
  for (int i = 0; i < ns; i++) { int k = idx_of(g, sc[i]); if (k >= 0) { p[k] += sw[i]; if (i < nr) mask[k] |= 1u << i; } }
  walk(g, p, x, 14);
  for (int hop = 0; hop < 2; hop++) for (int u = 0; u < g->nn; u++) if (mask[u] && g->n[u].expanded) for (int r = 0; r < g->n[u].nrec; r++) { int v = idx_of(g, g->n[u].rec[r]); if (v >= 0) mask[v] |= mask[u]; }
  int nexp = 0; DfTable df; make_df(g, &df, &nexp); Prof P; prof_make(g, &df, sc, sw, nr, &P, nexp);
  Cand *c = malloc(sizeof(Cand) * (size_t)(g->nn + 1)); int nc = 0; float mx = 0; for (int v = 0; v < g->nn; v++) if (!p[v] && x[v] > mx) mx = x[v];
  for (int v = 0; v < g->nn; v++) { TgNode *n = &g->n[v]; if (p[v] || x[v] <= 0 || !n->expanded || !n->imdb[0] || n->votes < 20 || !showable(n, in, P.genW, P.gid, P.ng)) continue; int nf2 = 0; for (int q = 0; q < in->nexcl; q++) if (!strcmp(in->excl[q], n->imdb)) nf2 = 1; if (nf2) continue;
    float s = x[v] / mx; if (nr == 2) { int both = (mask[v] & 3) == 3; s *= both ? 1.6f : 0.7f; } /* (a blend: what both reach) */
    s += 0.5f * facts_score(&df, n, &P, in, nexp); c[nc].i = v; c[nc].s = s; nc++; }
  qsort(c, (size_t)nc, sizeof(Cand), cand_cmp); int n = 0; for (int k = 0; k < nc && n < max; k++) { out[n].code = g->n[c[k].i].code; out[n].score = c[k].s; n++; }
  free(c); prof_free(&P); free_df(&df); free(p); free(x); free(mask); return n; }

int tg_expand(TgGraph *g, const int *codes, int n, const TgInput *in, TgFetch fetch, void *ud, volatile int *stop) { return expand(g, codes, n, in, fetch, ud, stop); }
int tg_resolve(TgGraph *g, const TasteSeed *s, int n, TgFetch fetch, void *ud, volatile int *stop) { return resolve(g, s, n, fetch, ud, stop); }
int tg_frontier(TgGraph *g, const TgInput *in, int ours, int *out, int max) {
  int sc[64]; float sw[64]; int npos = 0, ns = seeds_make(g, in, sc, sw, &npos, NULL);
  if (ours) return frontier(g, sc, sw, ns, out, max, in);
  float *x = calloc((size_t)g->nn + 1, sizeof(float)); unsigned char *isSeed = calloc((size_t)g->nn + 1, 1);
  for (int i = 0; i < ns; i++) { int k = idx_of(g, sc[i]); if (k >= 0) isSeed[k] = 1; const TgNode *s = tg_get(g, sc[i]); if (!s) continue; for (int r = 0; r < s->nrec; r++) { int v = idx_of(g, s->rec[r]); if (v >= 0) x[v] += sw[i] * fmaxf(0.05f, 1 - r / 40.0f); } }
  Cand *c = malloc(sizeof(Cand) * (size_t)(g->nn + 1)); int nc = 0;
  for (int v = 0; v < g->nn; v++) { const TgNode *n = &g->n[v]; if (isSeed[v] || x[v] <= 0 || !prefilter(n)) continue; if (n->imdb[0] && excluded(in, n->imdb)) continue; c[nc].i = v; c[nc].s = x[v]; nc++; }
  qsort(c, (size_t)nc, sizeof(Cand), cand_cmp); int n = 0; for (int k = 0; k < nc && n < max; k++) out[n++] = g->n[c[k].i].code;
  free(c); free(x); free(isSeed); return n; }
void tg_row_order(TgGraph *g, TgPick *p, int n, const float *mom, int moment, const int *continued, int ncont) {
  if (n <= 1 || !mom) return; int m = n < 40 ? n : 40; TcItem *it = calloc((size_t)m, sizeof *it); TgPick *cp = malloc(sizeof(TgPick) * (size_t)m); memcpy(cp, p, sizeof(TgPick) * (size_t)m);
  for (int i = 0; i < m; i++) { const TgNode *x = tg_get(g, p[i].code); it[i].score = p[i].score; it[i].idx = i; for (int k = 0; k < ncont; k++) it[i].continued |= continued[k] == p[i].code;
    if (x) { it[i].series = x->code & 1; it[i].runtime = x->runtime; it[i].ng = x->ng; memcpy(it[i].gen, x->gen, sizeof it[i].gen); } }
  tc_order(it, m, mom, moment); for (int i = 0; i < m; i++) p[i] = cp[it[i].idx]; free(it); free(cp); }

static void ymd(double t, char *out, size_t cap) { time_t x = (time_t)t; struct tm tm0; gmtime_r(&x, &tm0); snprintf(out, cap, "%04d-%02d-%02d", tm0.tm_year + 1900, tm0.tm_mon + 1, tm0.tm_mday); }
int tg_recent(TgGraph *g, const TgInput *in, TgFetch fetch, void *ud, int *out, int max, int *requests, volatile int *stop) {
  char a[16], b[16], c2[16]; ymd(in->now - 150 * 86400.0, a, sizeof a); ymd(in->now, b, sizeof b); ymd(in->now - 60 * 86400.0, c2, sizeof c2);
  int weak = in->rerank > 0 && in->rerank < 60, pm = weak ? 3 : 5, pt = weak ? 2 : 3; FJob q[20]; memset(q, 0, sizeof q); int nq = 0;
  /* this profile's genres (films' and series' own ids) and the languages it watches often besides its first */
  float gm[64] = { 0 }; int gmi[64], ngm = 0; float lsw[16] = { 0 }; char lss[16][4]; int nls = 0; float tot = 0;
  for (int i = 0; i < in->nseeds; i++) { if (in->seeds[i].w <= 0) continue; int c = tg_find(g, in->seeds[i].id); TgNode *x = c > 0 ? tg_get(g, c) : NULL; if (!x) continue; float w = in->seeds[i].w; tot += w;
    for (int k = 0; k < x->ng; k++) { int gg = x->gen[k] * 2 + (x->code & 1), j = 0; while (j < ngm && gmi[j] != gg) j++; if (j == ngm && ngm < 64) { gmi[ngm] = gg; gm[ngm] = 0; ngm++; } if (j < 64) gm[j] += w; }
    int j = 0; while (j < nls && strcmp(lss[j], x->lang)) j++; if (j == nls && nls < 16) { snprintf(lss[nls], 4, "%s", x->lang); lsw[nls] = 0; nls++; } if (j < 16) lsw[j] += w; }
  char gl[2][64] = { "", "" }; for (int tv = 0; tv < 2; tv++) for (int t = 0; t < 3; t++) { int b2 = -1; for (int j = 0; j < ngm; j++) { if ((gmi[j] & 1) != tv) continue; char nb[16]; snprintf(nb, sizeof nb, "%d", gmi[j] >> 1); if (strstr(gl[tv], nb)) continue; if (b2 < 0 || gm[j] > gm[b2]) b2 = j; }
      if (b2 >= 0) snprintf(gl[tv] + strlen(gl[tv]), sizeof gl[tv] - strlen(gl[tv]), "%s%d", gl[tv][0] ? "%7C" : "", gmi[b2] >> 1); }
  int kind[20];
  for (int i = 0; i < pm; i++) { kind[nq] = 0; snprintf(q[nq++].path, sizeof q[0].path, "/discover/movie?primary_release_date.gte=%s&primary_release_date.lte=%s&vote_count.gte=20&sort_by=popularity.desc&page=%d", a, b, i + 1); }
  for (int i = 0; i < pt; i++) { kind[nq] = 1; snprintf(q[nq++].path, sizeof q[0].path, "/discover/tv?air_date.gte=%s&air_date.lte=%s&vote_count.gte=20&sort_by=popularity.desc&page=%d", c2, b, i + 1); }
  if (gl[1][0]) { kind[nq] = 1; snprintf(q[nq++].path, sizeof q[0].path, "/discover/tv?air_date.gte=%s&air_date.lte=%s&vote_count.gte=10&with_genres=%s&sort_by=popularity.desc", c2, b, gl[1]); }
  if (gl[0][0]) { kind[nq] = 0; snprintf(q[nq++].path, sizeof q[0].path, "/discover/movie?primary_release_date.gte=%s&primary_release_date.lte=%s&vote_count.gte=10&with_genres=%s&sort_by=popularity.desc", a, b, gl[0]); }
  for (int j = 0; j < nls && nq + 2 <= (weak ? 10 : 16); j++) { if (!strcmp(lss[j], "en") || !lss[j][0] || tot <= 0 || lsw[j] / tot < 0.08f) continue; /* (a language at least 8 % of what it watches) */
    kind[nq] = 1; snprintf(q[nq++].path, sizeof q[0].path, "/discover/tv?air_date.gte=%s&air_date.lte=%s&with_original_language=%s&sort_by=popularity.desc", c2, b, lss[j]);
    kind[nq] = 0; snprintf(q[nq++].path, sizeof q[0].path, "/discover/movie?primary_release_date.gte=%s&primary_release_date.lte=%s&with_original_language=%s&sort_by=popularity.desc", a, b, lss[j]); }
  for (int i = 0; i < nq; i++) { q[i].fetch = fetch; q[i].ud = ud; }
  fetch_all(q, nq, in->atOnce, stop); if (requests) *requests += nq;
  int *all = malloc(sizeof(int) * 400), n = 0;
  for (int i = 0; i < nq; i++) { int tv = kind[i]; const cJSON *e; cJSON_ArrayForEach(e, cJSON_GetObjectItemCaseSensitive(q[i].ans, "results")) { if (n >= 400) break; int code = (int)jnum(e, "id") * 2 + tv; if (code <= 1) continue; TgNode *s = tg_add(g, code); if (!s) continue; stub_from(s, e, tv);
      int dup = 0; for (int k = 0; k < n && !dup; k++) dup = all[k] == code; if (!dup) all[n++] = code; } cJSON_Delete(q[i].ans); }
  /* which are worth their facts: the list's own facts against this profile's genres and languages, and how talked about */
  float gw[32] = { 0 }; int gid[32], ng = 0; float lw = 0, tw = 0; char lang[4] = "";
  { float lws[16] = { 0 }; char ls[16][4]; int nl = 0;
    for (int i = 0; i < in->nseeds; i++) { if (in->seeds[i].w <= 0) continue; int c = tg_find(g, in->seeds[i].id); TgNode *x = c > 0 ? tg_get(g, c) : NULL; if (!x) continue; float w = in->seeds[i].w; tw += w;
      for (int k = 0; k < x->ng; k++) { int j = 0; while (j < ng && gid[j] != x->gen[k]) j++; if (j == ng && ng < 32) { gid[ng] = x->gen[k]; gw[ng] = 0; ng++; } if (j < 32) gw[j] += w; }
      int j = 0; while (j < nl && strcmp(ls[j], x->lang)) j++; if (j == nl && nl < 16) { snprintf(ls[nl], 4, "%s", x->lang); lws[nl] = 0; nl++; } if (j < 16) lws[j] += w; }
    int bj = -1; for (int j = 0; j < nl; j++) if (bj < 0 || lws[j] > lws[bj]) bj = j; if (bj >= 0) { snprintf(lang, sizeof lang, "%s", ls[bj]); lw = tw > 0 ? lws[bj] / tw : 0; } }
  float maxPop = 1; for (int i = 0; i < n; i++) { TgNode *x = tg_get(g, all[i]); if (x && x->pop > maxPop) maxPop = x->pop; }
  Cand *c = malloc(sizeof(Cand) * (size_t)(n + 1)); int nc = 0;
  for (int i = 0; i < n; i++) { TgNode *x = tg_get(g, all[i]); if (!x) continue; if (x->imdb[0] && excluded(in, x->imdb)) continue; float gf = 0; for (int k = 0; k < x->ng; k++) for (int j = 0; j < ng; j++) if (gid[j] == x->gen[k] && tw > 0) gf += gw[j] / tw / x->ng;
    float lf = !strcmp(x->lang, lang) ? 1 : 0; for (int l = 0; l < in->nlangs; l++) if (!strcmp(in->langs[l], x->lang)) lf = 1;
    c[nc].i = (int)(x - g->n); c[nc].s = 0.6f * gf + 0.25f * lf * (lw > 0 ? 1 : 0.5f) + 0.35f * logf(1 + x->pop) / logf(1 + maxPop); nc++; }
  qsort(c, (size_t)nc, sizeof(Cand), cand_cmp);
  int want = weak ? 40 : 80, m = 0; if (want > max) want = max; int *pick = malloc(sizeof(int) * (size_t)(want + 1)); for (int k = 0; k < nc && m < want; k++) pick[m++] = g->n[c[k].i].code;
  int r = expand(g, pick, m, in, fetch, ud, stop); if (requests) *requests += r;
  int k = 0; for (int i = 0; i < m; i++) { TgNode *x = tg_get(g, pick[i]); if (x && x->expanded) out[k++] = pick[i]; }
  free(pick); free(c); free(all); return k; }
