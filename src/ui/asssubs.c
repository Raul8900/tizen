/* Styled ASS / SSA subtitles through libass, for an embedded track or a whole subtitle file (an addon's, any source).

   The thread: feeds libass the script header once and each event once (as the subtitle reader brings them), or a whole
   file at once, and renders
   only when what shows changes: at the next event start or end, after a seek, a new event that shows now, a new size;
   while an event with an animation (\t, \move, \k, \fad) shows, at the picture's rate, halved while a render takes over
   20 ms (down to a quarter). Renders above 100 ms through 3 s (at least 4, over 60 % of them) give up, not counting the 5 s after opening or a
   seek while libass's caches fill: the lines are drawn plain again (asssubs_too_slow). The blurs run in NEON on ARM
   TVs (c/blur_template.h). A finished
   frame is handed over whole: its pieces copied tight (8-bit alpha, colour, place), or, when libass says only the places
   moved, just the places.

   The main thread: puts a new frame's pieces in the atlas (pieces over 1000 px are cut in tiles), keeps them while the
   frame shows and draws one tinted quad each. Nothing runs while no styled track is open.

   Fonts: the file's own (its Matroska attachments, read once from the file, at most an eighth of the memory free and
   32 MB), else the bundled Inter (Noto Sans Arabic for Arabic, Persian and Urdu tracks) for every family the script
   names. No system fonts are ever scanned. libass's caches are kept small (the weakest TVs have 512 MB). */
#include "ui/asssubs.h"
#include "ui/atlas.h"
#include "ui/gfx.h"
#include "core/net.h"
#include "platform/plat.h"
#include "platform/mem.h"
#include "libass/ass.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <time.h>
#include <stdarg.h>

#define TILE 1000
static volatile double assLine; /* Settings › Subtitles › Position for styled lines: libass's line position, 0 = where the script puts them */
void asssubs_set_line(double pct) { assLine = pct < 0 ? 0 : pct > 100 ? 100 : pct; }
static volatile double assRenderMs; /* the renders' running average, for Stats for nerds */
double asssubs_render_ms(void) { return assRenderMs; }

typedef struct { int x, y, w, h; uint32_t color; unsigned char *bm; } Piece;   /* bm: w*h alpha, tight */
typedef struct { Piece *p; int n, posOnly; int fw, fh; } Frame;
typedef struct Inst {
  pthread_t th; pthread_mutex_t mu; pthread_cond_t cv; int dead;
  MkvSession *mkv; int track; char url[4096], lang[16]; char *script; /* script: a whole subtitle file instead of a track */
  /* from the main thread (under mu) */
  double t, tAt, rate; int playing; double fps; unsigned gen; int fw, fh, vw, vh; float vx, vy, vww, vhh, scale; int sample; double line; /* sample: the style being set: with no line at t, the file's nearest line shown in its own style */
  /* to it */
  Frame *pending; int slow, fail;
} Inst;
static Inst *cur;                                    /* the open one (main thread) */
static struct { Piece *p; int n; AtlasSlot *s; int *ns; int fw, fh; } shown; /* the frame on screen: its pieces and their atlas slots (several per tiled piece) */
static int failSaid, gotFrame; /* gotFrame: the open one's first frame has come */

static double wall(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void frame_free(Frame *f) { if (!f) return; if (!f->posOnly) for (int i = 0; i < f->n; i++) free(f->p[i].bm); free(f->p); free(f); }

/* ---- the file's fonts: its Attachments element, file by file, fonts only, within the cap ---- */
static int ebml_id(const unsigned char *b, int n, int o, unsigned *id) { if (o >= n) return 0; unsigned c = b[o]; int l = c & 0x80 ? 1 : c & 0x40 ? 2 : c & 0x20 ? 3 : c & 0x10 ? 4 : 0; if (!l || o + l > n) return 0; unsigned v = 0; for (int i = 0; i < l; i++) v = v * 256 + b[o + i]; *id = v; return l; }
static int ebml_size(const unsigned char *b, int n, int o, long long *sz) { if (o >= n) return 0; unsigned c = b[o]; int l = 1; unsigned m = 0x80; while (l <= 8 && !(c & m)) { l++; m >>= 1; } if (l > 8 || o + l > n) return 0; long long v = c & (m - 1); for (int i = 1; i < l; i++) v = v * 256 + b[o + i]; *sz = v; return l; }
static int read_at(NetRange *r, const char *url, long long at, long len, unsigned char **out, long *got) {
  long long total; int st; *out = NULL; *got = 0; return net_range_get(r, url, at, len, out, got, &total, &st, 15000) == NR_OK && *got > 0;
}
/* Arabic letters (U+0600-U+06FF: Arabic, Persian, Urdu) in a line, as UTF-8 */
static int has_arabic(const char *t) { for (; t && *t; t++) { unsigned char c = (unsigned char)*t; if (c >= 0xd8 && c <= 0xdb && ((unsigned char)t[1] & 0xc0) == 0x80) return 1; } return 0; }
static int is_font(const char *name, const char *mime) {
  const char *e = strrchr(name, '.');
  return strstr(mime, "font") || strstr(mime, "truetype") || strstr(mime, "opentype") || (e && (!strcasecmp(e, ".ttf") || !strcasecmp(e, ".otf") || !strcasecmp(e, ".ttc")));
}
/* the file's own fonts (its Attachments): fetched once per file on a thread of their own and kept, so the styled lines
   are drawn at once in the bundled font and again in the file's own when they are here (a renderer waited for every
   font before its first line: 40 s on a slow server), and styled turned off and on again, or another track of the same
   file, adds them at once from here instead of fetching them again */
typedef struct { char name[256]; unsigned char *d; long len; } FontBlob;
static pthread_mutex_t fcMu = PTHREAD_MUTEX_INITIALIZER;
static struct { char url[4096]; long long at; int state; FontBlob *f; int n; long long used; unsigned gen; } FC; /* state: 0 none, 1 fetching, 2 here */
typedef struct { char url[4096]; long long at; unsigned gen; } FontJob;
static void *font_fetch(void *arg) {
  FontJob *g = arg; plat_thread_background(15);
  long long cap = 32ll << 20; int fm = plat_mem_free_mb(); if (fm > 0 && (long long)fm * (1 << 20) / 8 < cap) cap = (long long)fm * (1 << 20) / 8;
  FontBlob *fs = NULL; int nf = 0; long long used = 0;
  NetRange *r = net_range_new(); unsigned char *b; long n;
  if (r && read_at(r, g->url, g->at, 16, &b, &n)) {
    unsigned id; long long sz; int il = ebml_id(b, (int)n, 0, &id), sl = il ? ebml_size(b, (int)n, il, &sz) : 0; free(b);
    if (il && id == 0x1941A469 && sl) { long long p = g->at + il + sl, end = p + sz;
      while (p < end && __atomic_load_n(&FC.gen, __ATOMIC_RELAXED) == g->gen) {
        if (!read_at(r, g->url, p, 4096, &b, &n)) break; /* an AttachedFile's head: name, type, then its data */
        int al = ebml_id(b, (int)n, 0, &id), as = al ? ebml_size(b, (int)n, al, &sz) : 0; if (!al || !as) { free(b); break; }
        long long fileEnd = p + al + as + sz; char name[256] = "", mime[96] = ""; long long dataAt = -1, dataLen = 0;
        if (id == 0x61A7) for (int o = al + as; o < n; ) { unsigned cid; long long cs; int cl = ebml_id(b, (int)n, o, &cid), csl = cl ? ebml_size(b, (int)n, o + cl, &cs) : 0; if (!cl || !csl) break;
          int d = o + cl + csl;
          if (cid == 0x465C) { dataAt = p + d; dataLen = cs; break; }
          if (d + cs > n) break;
          if (cid == 0x466E) snprintf(name, sizeof name, "%.*s", (int)(cs < 255 ? cs : 255), b + d); else if (cid == 0x4660) snprintf(mime, sizeof mime, "%.*s", (int)(cs < 95 ? cs : 95), b + d);
          o = d + (int)cs; }
        free(b);
        if (dataAt > 0 && dataLen > 0 && dataLen < (24 << 20) && is_font(name, mime) && used + dataLen <= cap) {
          unsigned char *f; long got; if (read_at(r, g->url, dataAt, (long)dataLen, &f, &got) && got == dataLen) { FontBlob *nfs = realloc(fs, sizeof *fs * (size_t)(nf + 1)); if (nfs) { fs = nfs; snprintf(fs[nf].name, sizeof fs[nf].name, "%s", name); fs[nf].d = f; fs[nf].len = dataLen; nf++; used += dataLen; f = NULL; } } free(f);
        }
        if (fileEnd <= p) break; p = fileEnd; } } }
  if (r) net_range_free(r);
  pthread_mutex_lock(&fcMu);
  if (FC.gen == g->gen) { FC.f = fs; FC.n = nf; FC.used = used; FC.state = 2; fprintf(stderr, "[ass] %d font(s) from the file, %.1f MB (at most %.0f MB here)\n", nf, used / 1048576.0, cap / 1048576.0); fs = NULL; nf = 0; }
  pthread_mutex_unlock(&fcMu);
  for (int i = 0; i < nf; i++) free(fs[i].d); free(fs); free(g); return NULL;
}
static void fonts_want(const char *url, long long at) { /* the file's fonts fetched unless they are here or on their way */
  pthread_mutex_lock(&fcMu);
  if (FC.state && FC.at == at && !strcmp(FC.url, url)) { pthread_mutex_unlock(&fcMu); return; }
  for (int i = 0; i < FC.n; i++) free(FC.f[i].d); free(FC.f); FC.f = NULL; FC.n = 0; FC.used = 0;
  snprintf(FC.url, sizeof FC.url, "%s", url); FC.at = at; FC.state = 1; unsigned g = __atomic_add_fetch(&FC.gen, 1, __ATOMIC_RELAXED);
  pthread_mutex_unlock(&fcMu);
  FontJob *j = calloc(1, sizeof *j); if (!j) return; snprintf(j->url, sizeof j->url, "%s", url); j->at = at; j->gen = g;
  pthread_t th; if (pthread_create(&th, NULL, font_fetch, j)) free(j); else pthread_detach(th); }
static int fonts_add(ASS_Library *lib, const char *url, long long at) { /* the file's fonts into this renderer's library: -1 not here yet, else how many */
  pthread_mutex_lock(&fcMu); int r = -1;
  if (FC.state == 2 && FC.at == at && !strcmp(FC.url, url)) { r = FC.n; for (int i = 0; i < FC.n; i++) ass_add_font(lib, FC.f[i].name, (char *)FC.f[i].d, (int)FC.f[i].len); } /* (libass keeps its own copy) */
  pthread_mutex_unlock(&fcMu); return r; }

/* ---- the thread ---- */
static void ass_log(int level, const char *fmt, va_list va, void *ud) { (void)ud; if (level > 2) return; char b[256]; vsnprintf(b, sizeof b, fmt, va); fprintf(stderr, "[ass] libass: %s\n", b); } /* errors and warnings only */
static void feed(void *ud, const char *ev, double s, double e) { if (getenv("SB_ASS_EVLOG")) fprintf(stderr, "[ass] event %.2f-%.2f %.60s\n", s, e, ev); ass_process_chunk((ASS_Track *)ud, (char *)ev, (int)strlen(ev), (long long)llround(s * 1000), (long long)llround((e - s) * 1000)); }
/* the next moment what shows can change (an event starting or ending), and whether an animated one shows now */
/* an event animates now: \t, \move and karaoke over its whole time, a plain \fad(in,out) only while it fades (the rest of
   it is still: the fade's end and the fade-out's start count as changes) */
static int animates(const ASS_Event *e, long long now, long long *edge) {
  const char *x = e->Text; if (!x) return 0;
  if (strstr(x, "\\t(") || strstr(x, "\\move") || strstr(x, "\\k") || strstr(x, "\\K") || strstr(x, "\\fade(")) return 1;
  const char *f = strstr(x, "\\fad("); if (!f) return 0;
  int a = 0, b = 0; if (sscanf(f + 5, "%d , %d", &a, &b) < 1 && sscanf(f + 5, "%d,%d", &a, &b) < 1) return 1;
  long long in = e->Start + a, out = e->Start + e->Duration - b;
  if (now < in || now >= out) return 1;
  *edge = in > now ? in : out; return 0;
}
static long long next_change(ASS_Track *t, long long now, int *anim) {
  long long nx = -1; *anim = 0;
  for (int i = 0; i < t->n_events; i++) { ASS_Event *e = &t->events[i]; long long s = e->Start, en = e->Start + e->Duration;
    if (s > now) { if (nx < 0 || s < nx) nx = s; }
    else if (en > now) { long long edge = -1; if (nx < 0 || en < nx) nx = en; if (!*anim && animates(e, now, &edge)) *anim = 1; if (edge > now && edge < nx) nx = edge; } }
  return nx;
}
static void *run(void *arg) {
  Inst *A = arg; plat_thread_background(5); /* (below the drawing and the file reader: at normal priority its heavy renders kept the reader of the lines it draws waiting) */
  char font[1200], fam[32]; int ar = !strncasecmp(A->lang, "ar", 2) || !strncasecmp(A->lang, "fa", 2) || !strncasecmp(A->lang, "per", 3) || !strncasecmp(A->lang, "ur", 2);
  snprintf(font, sizeof font, "%s/fonts/%s", plat_asset_dir(), ar ? "NotoSansArabic.ttf" : "InterVariable.ttf"); snprintf(fam, sizeof fam, "%s", ar ? "Noto Sans Arabic" : "Inter");
  ASS_Library *lib = ass_library_init(); if (lib) ass_set_message_cb(lib, ass_log, NULL);
  ASS_Renderer *rd = lib ? ass_renderer_init(lib) : NULL; ASS_Track *tr = lib ? ass_new_track(lib) : NULL;
  if (!rd || !tr) { fprintf(stderr, "[ass] libass would not start\n"); pthread_mutex_lock(&A->mu); A->fail = 1; pthread_mutex_unlock(&A->mu); goto out; }
  ass_set_extract_fonts(lib, 1); /* (a script's own [Fonts]) */ ass_set_cache_limits(rd, 800, 12); ass_set_hinting(rd, ASS_HINTING_NONE); ass_set_shaper(rd, ASS_SHAPING_COMPLEX);
  int fontsIn = 0, fontsDone = 0, arScan = 0; long long attach = -1; /* (arScan: the lines already looked at for Arabic) */ unsigned cursor = 0, gen = ~0u; int haveHeader = 0, fw = 0, fh = 0, vw = 0, vh = 0; float scale = 0; double line = 0;
  long long nextAt = -1, lastNow = -1; int anim = 0, lastSmp = 0; double warmAt = wall(); unsigned warmGen = ~0u; int level = 0;
  struct { double at[256]; unsigned char slow[256]; int h, n, ns; double from; } win = { { 0 }, { 0 }, 0, 0, 0, 0 }; /* the renders of the last 3 s (past the warm-up), and whether each took over 100 ms */
  struct { int n, frames; double sum, max, at; } stat = { 0, 0, 0, 0, wall() }; /* a line in the log every 30 s while it renders */
  for (;;) {
    pthread_mutex_lock(&A->mu);
    if (A->dead) { pthread_mutex_unlock(&A->mu); break; }
    double t = A->t + (A->playing ? (wall() - A->tAt) * A->rate : 0), rate = A->rate, fps = A->fps > 1 ? A->fps : 24; int playing = A->playing; unsigned g = A->gen; int smp = A->sample;
    int nfw = A->fw, nfh = A->fh, nvw = A->vw, nvh = A->vh; float nsc = A->scale, vx = A->vx, vy = A->vy, vww = A->vww, vhh = A->vhh;
    int fed = 0;
    char *scr = haveHeader ? NULL : A->script; if (scr) A->script = NULL;
    MkvSession *mkv = A->mkv; int track = A->track;
    pthread_mutex_unlock(&A->mu);
    /* A->mkv is retained for the lifetime of Inst, so MKV queries and libass chunk processing run strictly off A->mu. */
    if (!haveHeader && mkv && mkv_listed(mkv)) { mkv_style(mkv, track, 1); char *h = mkv_track_header(mkv, track); if (h) { ass_process_codec_private(tr, h, (int)strlen(h)); free(h); } haveHeader = 1; attach = mkv_attachments_at(mkv); }
    if (haveHeader && mkv) fed = mkv_events_since(mkv, track, &cursor, feed, tr);
    if (scr) { ASS_Track *w = ass_read_memory(lib, scr, strlen(scr), NULL); free(scr); haveHeader = 1; /* (all of it: script info, styles, events; off the lock) */
      if (w) { ass_free_track(tr); tr = w; fprintf(stderr, "[ass] the file: %d styles, %d events\n", tr->n_styles, tr->n_events); } else { fprintf(stderr, "[ass] the file could not be read: plain lines\n"); pthread_mutex_lock(&A->mu); A->fail = 2; pthread_mutex_unlock(&A->mu); goto out; } }
    if (!haveHeader || nfw <= 0) { pthread_mutex_lock(&A->mu); if (!A->dead) { struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 200000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; } pthread_cond_timedwait(&A->cv, &A->mu, &ts); } pthread_mutex_unlock(&A->mu); continue; }
    if (!fontsDone) { fontsDone = 1; ass_set_fonts(rd, font, fam, ASS_FONTPROVIDER_NONE, NULL, 0); /* first lines in the bundled font at once */
      if (attach >= 0) fonts_want(A->url, attach); } /* (the file's own: fetched on their own thread, or here already) */
    if (attach >= 0 && !fontsIn) { int k = fonts_add(lib, A->url, attach); if (k >= 0) { fontsIn = 1; if (k > 0) { ass_set_fonts(rd, font, fam, ASS_FONTPROVIDER_NONE, NULL, 1); gen = ~0u; } } } /* (here: drawn again in them) */
    /* a track that doesn't say it is Arabic but has Arabic lines: Noto Sans Arabic from then on (it carries the Latin
       letters too); in Inter, which has none, every Arabic letter showed as a box. Once, on the first such line */
    if (!ar) for (; arScan < tr->n_events; arScan++) if (has_arabic(tr->events[arScan].Text)) {
        ar = 1; snprintf(font, sizeof font, "%s/fonts/NotoSansArabic.ttf", plat_asset_dir()); snprintf(fam, sizeof fam, "Noto Sans Arabic");
        ass_set_fonts(rd, font, fam, ASS_FONTPROVIDER_NONE, NULL, 1); gen = ~0u; fprintf(stderr, "[ass] Arabic lines in a track that doesn't say so: Noto Sans Arabic\n"); break; }
    double nl = assLine; int lineCh = nl != line; if (lineCh) { line = nl; ass_set_line_position(rd, line); } /* the viewer's subtitle position: dialogue raised, signs where the film put them */
    int resized = nfw != fw || nfh != fh || nvw != vw || nvh != vh || nsc != scale || lineCh;
    if (resized) { fw = nfw; fh = nfh; vw = nvw; vh = nvh; scale = nsc; ass_set_frame_size(rd, fw, fh); if (vw > 0 && vh > 0) ass_set_storage_size(rd, vw, vh);
      /* the picture's own rectangle inside the frame: the script is laid out over it */
      float k = fw / 1920.0f; int l = (int)(vx * k), tp = (int)(vy * (fh / 1080.0f)), rr = fw - (int)((vx + vww) * k), bb = fh - (int)((vy + vhh) * (fh / 1080.0f));
      ass_set_margins(rd, tp > 0 ? tp : 0, bb > 0 ? bb : 0, l > 0 ? l : 0, rr > 0 ? rr : 0); ass_set_use_margins(rd, 0); ass_set_font_scale(rd, scale > 0 ? scale : 1); }
    long long now = llround(t * 1000);
    int jumped = lastNow >= 0 && now < lastNow - 50; /* (seeks come as a new gen) */
    int smpCh = smp != lastSmp; lastSmp = smp;
    int force = g != gen || resized || jumped || lastNow < 0 || smpCh, need;
    if (force || fed) need = 1;                                                         /* (a new event may show now) */
    else if (!playing) need = 0;
    else if (anim) need = now >= lastNow + ((long long)(1000 / fps) << level) - 2;       /* an animation: the picture's rate */
    else need = nextAt >= 0 && now >= nextAt;                                           /* the next start or end */
    if (need) {
      int changed = 0; double t0 = wall();
      ASS_Image *im = ass_render_frame(rd, tr, now, &changed);
      if (smp && !im && tr->n_events > 0) { long long best = -1, bd = -1; /* the style being set and no line now: the file's nearest line, in its own style, with the viewer's size, place and brightness */
        for (int i = 0; i < tr->n_events; i++) { ASS_Event *e = &tr->events[i]; if (e->Duration <= 0 || !e->Text || !e->Text[0]) continue; long long mid = e->Start + (e->Duration > 1000 ? 500 : e->Duration / 2), d = mid > now ? mid - now : now - mid; if (bd < 0 || d < bd) { bd = d; best = mid; } }
        if (best >= 0) { im = ass_render_frame(rd, tr, best, &changed); changed = 2; } }
      if (smpCh) changed = 2;
      { static int slowDev = -1; if (slowDev < 0) slowDev = getenv("SB_ASS_SLOW") ? atoi(getenv("SB_ASS_SLOW")) : 0; if (slowDev) { struct timespec z = { 0, slowDev * 1000000L }; nanosleep(&z, NULL); } } /* development: SB_ASS_SLOW=<ms> per render */
      double ms = (wall() - t0) * 1000;
      if (g != gen || resized) changed = 2;
      gen = g; lastNow = now; nextAt = next_change(tr, now, &anim);
      if (changed) {
        Frame *f = calloc(1, sizeof *f); int cnt = 0; for (ASS_Image *i = im; i; i = i->next) if (i->w > 0 && i->h > 0) cnt++;
        f->p = calloc(cnt ? cnt : 1, sizeof *f->p); f->posOnly = changed == 1; f->fw = fw; f->fh = fh;
        for (ASS_Image *i = im; i; i = i->next) { if (i->w <= 0 || i->h <= 0) continue; Piece *p = &f->p[f->n++]; p->x = i->dst_x; p->y = i->dst_y; p->w = i->w; p->h = i->h; p->color = i->color;
          if (!f->posOnly) { p->bm = malloc((size_t)i->w * i->h); if (p->bm) for (int y = 0; y < i->h; y++) memcpy(p->bm + (size_t)y * i->w, i->bitmap + (size_t)y * i->stride, i->w); } }
        pthread_mutex_lock(&A->mu);
        if (A->pending && A->pending->posOnly == 0 && f->posOnly) { /* the last whole frame was not taken yet: its places move, it stays whole */
          if (A->pending->n == f->n) for (int i = 0; i < f->n; i++) { A->pending->p[i].x = f->p[i].x; A->pending->p[i].y = f->p[i].y; }
          frame_free(f); }
        else { frame_free(A->pending); A->pending = f; }
        pthread_mutex_unlock(&A->mu);
      }
      { double rm = (wall() - t0) * 1000; assRenderMs = assRenderMs > 0 ? assRenderMs * 0.9 + rm * 0.1 : rm; } /* (Stats for nerds) */
      stat.n++; stat.sum += (wall() - t0) * 1000; if ((wall() - t0) * 1000 > stat.max) stat.max = (wall() - t0) * 1000; if (changed) stat.frames++;
      if (wall() - stat.at > (getenv("SB_ASS_NOFAIL") ? 10 : 30) && stat.n) { fprintf(stderr, "[ass] %d renders (%d changed) in %.0f s: %.1f ms on average, %.1f at most, %d events, rate 1/%d\n", stat.n, stat.frames, wall() - stat.at, stat.sum / stat.n, stat.max, tr->n_events, 1 << level); stat.n = stat.frames = 0; stat.sum = stat.max = 0; stat.at = wall(); }
      if (anim && ms > 20 && level < 2) level++; else if (!anim || ms < 8) level = 0; /* half the rate while renders are slow */
      { static int keep = -1; if (keep < 0) keep = getenv("SB_ASS_NOFAIL") != NULL; if (keep) ms = 0; } /* (development: measuring, never giving up) */
      if (g != warmGen) { warmGen = g; warmAt = wall(); win.h = win.n = win.ns = 0; win.from = 0; } /* (a seek or a new size: its caches warm up again, counted afresh) */
      if (wall() - warmAt > 5) { double nw = wall(); if (!win.from) win.from = nw; /* most renders of a whole 3 s over 100 ms (at least 4, over 60 %): two slow ones 3 s apart, on a thread below the drawing, are not */
        if (win.n == 256) { win.ns -= win.slow[win.h]; win.h = (win.h + 1) % 256; win.n--; }
        int at = (win.h + win.n) % 256; win.at[at] = nw; win.slow[at] = ms > 100; win.ns += ms > 100; win.n++;
        while (win.n && nw - win.at[win.h] > 3) { win.ns -= win.slow[win.h]; win.h = (win.h + 1) % 256; win.n--; }
        if (nw - win.from >= 3 && win.ns >= 4 && win.ns * 10 > win.n * 6 && nw - win.at[win.h] >= 2.5) { /* (and the window itself 2.5 s or more: a few slow ones after a quiet stretch are not a slow track) */ fprintf(stderr, "[ass] %d of %d renders in 3 s over 100 ms: plain lines from now on\n", win.ns, win.n); pthread_mutex_lock(&A->mu); A->fail = 1; pthread_mutex_unlock(&A->mu); break; } }
    }
    /* sleep until the next change (or the next animation step), a new event, or a nudge from the main thread */
    double wait = 0.25;
    if (playing) { long long due = anim ? lastNow + ((long long)(1000 / fps) << level) : nextAt; if (due >= 0) { double w = (due - now) / 1000.0 / (rate > 0 ? rate : 1) + 0.0005; if (w < wait) wait = w; } }
    if (!need && wait < 0.002) wait = 0.002; /* (never a spin while the moment comes) */
    if (wait > 0.001) { pthread_mutex_lock(&A->mu); if (!A->dead && A->gen == gen) { struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); long long ns = ts.tv_nsec + (long long)(wait * 1e9); ts.tv_sec += ns / 1000000000; ts.tv_nsec = ns % 1000000000; pthread_cond_timedwait(&A->cv, &A->mu, &ts); } pthread_mutex_unlock(&A->mu); }
  }
out:
  if (tr) ass_free_track(tr); if (rd) ass_renderer_done(rd); if (lib) ass_library_done(lib);
  pthread_mutex_lock(&A->mu); int gone = A->dead; pthread_mutex_unlock(&A->mu);
  if (gone) { if (A->mkv) mkv_release(A->mkv); frame_free(A->pending); free(A->script); pthread_mutex_destroy(&A->mu); pthread_cond_destroy(&A->cv); free(A); } /* (else the main thread frees it when it closes) */
  else { pthread_mutex_lock(&A->mu); A->dead = 2; pthread_mutex_unlock(&A->mu); }
  return NULL;
}

/* ---- the main thread ---- */
static void shown_clear(void) {
  for (int i = 0; i < shown.n; i++) { for (int k = 0; k < shown.ns[i]; k++) atlas_release(&shown.s[i * 4 + k]); free(shown.p[i].bm); }
  free(shown.p); free(shown.s); free(shown.ns); memset(&shown, 0, sizeof shown);
}
static void upload(int i) { /* a piece into the atlas: whole, or as tiles of up to TILE px (at most 2x2: bigger is cut short) */
  Piece *p = &shown.p[i]; shown.ns[i] = 0; if (!p->bm) return;
  int tx = (p->w + TILE - 1) / TILE, ty = (p->h + TILE - 1) / TILE; if (tx > 2) tx = 2; if (ty > 2) ty = 2;
  for (int y = 0; y < ty; y++) for (int x = 0; x < tx; x++) {
    int w = p->w - x * TILE, h = p->h - y * TILE; if (w > TILE) w = TILE; if (h > TILE) h = TILE; if (w <= 0 || h <= 0) continue;
    unsigned char *b = p->bm; unsigned char *tmp = NULL;
    if (tx > 1 || ty > 1) { tmp = malloc((size_t)w * h); if (!tmp) continue; for (int r = 0; r < h; r++) memcpy(tmp + (size_t)r * w, p->bm + (size_t)(y * TILE + r) * p->w + x * TILE, w); b = tmp; }
    AtlasSlot *s = &shown.s[i * 4 + shown.ns[i]]; if (atlas_put(b, w, h, -1, 1, s)) shown.ns[i]++; free(tmp);
  }
}
static void start(MkvSession *mkv, int n, char *script, const char *url, const char *lang) {
  asssubs_close(); failSaid = 0; gotFrame = 0;
  Inst *A = calloc(1, sizeof *A); if (!A) { free(script); return; }
  A->mkv = mkv; if (mkv) mkv_retain(mkv); A->track = n; A->script = script; snprintf(A->url, sizeof A->url, "%s", url ? url : ""); snprintf(A->lang, sizeof A->lang, "%s", lang ? lang : ""); A->tAt = wall(); A->scale = 1; A->rate = 1;
  pthread_mutex_init(&A->mu, NULL); pthread_cond_init(&A->cv, NULL);
  if (pthread_create(&A->th, NULL, run, A)) { if (A->mkv) mkv_release(A->mkv); pthread_mutex_destroy(&A->mu); pthread_cond_destroy(&A->cv); free(A->script); free(A); return; }
  pthread_detach(A->th); cur = A;
  if (script) fprintf(stderr, "[ass] styled: a subtitle file (%s)\n", lang && *lang ? lang : "?"); else fprintf(stderr, "[ass] styled: track %d (%s)\n", n, lang && *lang ? lang : "?");
}
void asssubs_open(MkvSession *mkv, int n, const char *url, const char *lang) { start(mkv, n, NULL, url, lang); }
void asssubs_open_script(const char *script, const char *lang) { char *c = script ? strdup(script) : NULL; if (c) start(NULL, -1, c, NULL, lang); }
void asssubs_close(void) {
  shown_clear(); gotFrame = 0; if (!cur) return;
  Inst *A = cur; cur = NULL;
  pthread_mutex_lock(&A->mu); int ended = A->dead == 2; A->dead = 1; pthread_cond_signal(&A->cv); pthread_mutex_unlock(&A->mu); /* it never touches the reader after this */
  if (ended) { if (A->mkv) mkv_release(A->mkv); frame_free(A->pending); free(A->script); pthread_mutex_destroy(&A->mu); pthread_cond_destroy(&A->cv); free(A); }
}
int asssubs_on(void) { return cur != NULL; }
int asssubs_ready(void) { return cur && gotFrame; }
int asssubs_too_slow(void) {
  if (!cur || failSaid) return 0; pthread_mutex_lock(&cur->mu); int f = cur->fail; pthread_mutex_unlock(&cur->mu);
  if (f) failSaid = 1; return f;
}
void asssubs_tick(double t, double rate, int playing, double fps, float vx, float vy, float vw, float vh, int videoW, int videoH, float scale) {
  Inst *A = cur; if (!A) return;
  float k = gfx_scale(); int fw = (int)(1920 * k + 0.5f), fh = (int)(1080 * k + 0.5f); if (fw > 1920) { fw = 1920; fh = 1080; } /* the drawable's pixels, at most full HD */
  pthread_mutex_lock(&A->mu);
  double pred = A->t + (A->playing ? (wall() - A->tAt) * A->rate : 0);
  int nudge = fabs(pred - t) > 0.3 || playing != A->playing || fw != A->fw || fh != A->fh || videoW != A->vw || videoH != A->vh || scale != A->scale || vx != A->vx || vy != A->vy || vw != A->vww || vh != A->vhh;
  if (fabs(pred - t) > 0.3) A->gen++; /* a seek (or a delay changed): everything again at once */
  A->t = t; A->tAt = wall(); A->rate = rate > 0 ? rate : 1; A->playing = playing; A->fps = fps; A->fw = fw; A->fh = fh; A->vw = videoW; A->vh = videoH; A->scale = scale; A->vx = vx; A->vy = vy; A->vww = vw; A->vhh = vh;
  if (A->line != assLine) { A->line = assLine; nudge = 1; } /* (the position changed: drawn again now, paused too) */
  if (nudge) pthread_cond_signal(&A->cv);
  Frame *f = A->pending; A->pending = NULL;
  pthread_mutex_unlock(&A->mu);
  if (!f) return;
  if (f->posOnly && f->n == shown.n) { for (int i = 0; i < f->n; i++) { shown.p[i].x = f->p[i].x; shown.p[i].y = f->p[i].y; } frame_free(f); return; } /* only the places moved */
  if (f->posOnly) { frame_free(f); return; } /* (a move for a frame that never came: the next whole one follows) */
  shown_clear(); gotFrame = 1; shown.n = f->n; shown.p = f->p; shown.fw = f->fw; shown.fh = f->fh; f->p = NULL; f->n = 0; free(f);
  shown.s = calloc(shown.n ? shown.n * 4 : 1, sizeof *shown.s); shown.ns = calloc(shown.n ? shown.n : 1, sizeof *shown.ns);
  for (int i = 0; i < shown.n; i++) upload(i);
}
static float brightK = 1; void asssubs_brightness(float k) { brightK = k <= 0 ? 1 : k > 1 ? 1 : k; } /* the viewer's subtitle brightness: the colours toward black */
void asssubs_sample(int on) { Inst *A = cur; if (!A) return; on = !!on; pthread_mutex_lock(&A->mu); if (A->sample != on) { A->sample = on; pthread_cond_signal(&A->cv); } pthread_mutex_unlock(&A->mu); }
int asssubs_visible(void) { return cur && shown.n > 0 && shown.fw > 0; } /* a styled line on screen now */
void asssubs_draw(void) {
  if (!cur || !shown.n || shown.fw <= 0) return;
  float kx = 1920.0f / shown.fw, ky = 1080.0f / shown.fh;
  for (int i = 0; i < shown.n; i++) { Piece *p = &shown.p[i]; uint32_t c = ((uint32_t)(255 - (p->color & 0xff)) << 24) | (p->color >> 8); if (!(c >> 24)) continue;
    if (brightK < 0.999f) c = (c & 0xff000000u) | ((uint32_t)(((c >> 16) & 255) * brightK) << 16) | ((uint32_t)(((c >> 8) & 255) * brightK) << 8) | (uint32_t)((c & 255) * brightK);
    int tx = (p->w + TILE - 1) / TILE; if (tx > 2) tx = 2;
    for (int k = 0; k < shown.ns[i]; k++) { AtlasSlot *s = &shown.s[i * 4 + k];
      if (!atlas_valid(s)) { for (int j = 0; j < shown.ns[i]; j++) atlas_release(&shown.s[i * 4 + j]); upload(i); s = &shown.s[i * 4 + k]; if (k >= shown.ns[i] || !atlas_valid(s)) break; } /* its page was reused: in again */
      int ox = (k % tx) * TILE, oy = (k / tx) * TILE; float u0, v0, u1, v1; atlas_uv(s, &u0, &v0, &u1, &v1); atlas_touch(s);
      gfx_alpha_tex_uv(atlas_tex(s->page), (p->x + ox) * kx, (p->y + oy) * ky, s->w * kx, s->h * ky, c, u0, v0, u1, v1); }
  }
}
