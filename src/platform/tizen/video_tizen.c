/* The formatting is rough and I'm not going to bother. Pull requests that fix it are welcome; complaints without one help neither me nor the end user. */
/* Video on Samsung Tizen TVs (native package): the TV's own media player (capi-media-player), its picture on the
   hardware video plane under the app's window, as the TV's own toolkit plays video. The library is found at run time
   (dlopen), so the app still starts on a set without it. Callbacks only publish events. video_pump owns
   startup decisions and the player-service worker serializes native commands after prepare. */
#include "core/video.h"
#include "core/resume_reveal.h"
#include <dlfcn.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <math.h>
#include <strings.h>
#include <ctype.h>
#include <SDL2/SDL.h>
#include <pthread.h>
#include "core/net.h"
#include "core/hproxy.h"

enum { PS_NONE = 0, PS_IDLE, PS_READY, PS_PLAYING, PS_PAUSED };
enum { ST_AUDIO = 1, ST_VIDEO = 2, ST_TEXT = 3 };
enum { DT_OVERLAY = 0 };
enum { DM_LETTER_BOX = 0, DM_FULL_SCREEN = 2, DM_CROPPED_FULL = 3, DM_DST_ROI = 5 };

typedef void (*cb0)(void *);
typedef void (*cbi)(int, void *);
static struct {
  int (*create)(void **); int (*destroy)(void *); int (*set_uri)(void *, const char *);
  int (*set_ecore_wl_display)(void *, int, void *, int, int, int, int); int (*set_display_mode)(void *, int); int (*set_display_roi_area)(void *, int, int, int, int);
  int (*prepare_async)(void *, cb0, void *); int (*unprepare)(void *); int (*start)(void *); int (*stop)(void *); int (*pause)(void *);
  int (*set_play_position)(void *, int, bool, cb0, void *); int (*get_play_position)(void *, int *); int (*get_duration)(void *, int *); int (*get_state)(void *, int *);
  int (*set_completed_cb)(void *, cb0, void *); int (*set_error_cb)(void *, cbi, void *); int (*set_buffering_cb)(void *, cbi, void *);
  int (*get_track_count)(void *, int, int *); int (*get_track_language_code)(void *, int, int, char **); int (*get_current_track)(void *, int, int *); int (*select_track)(void *, int, int);
  int (*set_playback_rate)(void *, float); int (*set_volume)(void *, float, float); int (*get_video_size)(void *, int *, int *); int (*get_streaming_download_progress)(void *, int *, int *);
  int (*get_codec_info)(void *, char **, char **); int (*set_subtitle_silent)(void *, int);
  int (*set_video_roi)(void *, double, double, double, double);
  int (*set_streaming_buffering_time)(void *, int, int);
} P;
static void *lib, *win, *pl;

static _Atomic int st = VID_IDLE;
static char curUrl[4096], err[160], timedBase[4096];
static double timedDur, timedFrom, timedSeekAt; static int timedSeekWant; /* (revision 13: a burst of seeks reopens once, 0.4 s after the last) */ /* a stream that can't seek: each seek loads <base>?t=<s>, times count from timedFrom */
static double evLoadAt; static int evBufOn; /* (the load's moment and the buffering word last logged) */
static _Atomic int evCompleted, evError, evBuffering = -1;
static unsigned seekId, seekPending; /* main thread's seek and the token still waiting for a callback */
static double seekGuardUntil;
static double ctlAt, fixAt; static int fixSaid; static volatile int refusedSaid; /* (refusedSaid: the worker's refusal lines, a few a stream) */ /* (play_fix: the last play, pause or seek sent; the last correction) */
static int startWait, wantPause, pendingSeekMs = -1, seeking, liveShown, vol = 100, setWin; static double seekTo, seekAt; /* (a Samsung does not always call back when a seek is done: its position says it) */
static double posSec, posAt, durSec, lastPollAt, timeFloor = -1, bufAt, bufPos;
static int lastBufPct = -1;
static ResumeClock resumeClock;
static int resumeBoosted;
static int vW, vH; /* the frame's size, once prepared */
static int audioUnsup, viaApp; /* viaApp: this stream already goes through the app's own connection (hproxy) */
static float wx, wy, ww = 1920, wh = 1080;
extern void sbh_drawable(int *w, int *h); /* (the drawing surface: 1920x1080 on the sets seen, read rather than assumed) */
static void screen(int *w, int *h) { sbh_drawable(w, h); if (*w < 640 || *h < 360) { *w = 1920; *h = 1080; } }
/* Record every startup call in diagnostic packages, including the fast ones.
   The origin belongs to the handle. It changes only once the old worker is idle. */
#ifdef SB_TPK_NETLOG
static Uint32 traceOrigin;
static _Atomic unsigned traceGen;
static void startup_stage(const char *stage, Uint32 at, Uint32 elapsed) {
  unsigned g = traceGen;
  if (g) fprintf(stderr, "[native-open] gen=%u at=%u ms stage=%s cost=%u ms\n",
                 g, (unsigned)(at - traceOrigin), stage, (unsigned)elapsed);
}
#define STAGE(name) startup_stage(name, SDL_GetTicks(), 0)
#else
#define STAGE(name) ((void)0)
#define startup_stage(name, at, elapsed) ((void)0)
#endif
#define TC(nm, e) ({ Uint32 tc0_ = SDL_GetTicks(); __typeof__(e) tcr_ = (e); Uint32 tcd_ = SDL_GetTicks() - tc0_; \
  startup_stage(nm, tc0_, tcd_); \
  if (tcd_ >= 30) fprintf(stderr, "[video-tizen] slow call: %s %u ms%s\n", nm, (unsigned)tcd_, pthread_equal(pthread_self(), qThread) ? " (worker)" : ""); tcr_; })
static pthread_t qThread;
static double now_s(void) { return SDL_GetTicks() / 1000.0; }
static unsigned tGen = 1; /* (the stream and its track choice) */

/* Every call into the TV's player service after a stream is created goes to one worker thread, in the order asked:
   the service answers one call at a time and can hold one for seconds (a jump 2 s, the volume 1.35-4.9 s while a film
   prepares, closing a stream on a stuck server 21 s, a state asked behind them as long: all measured), which froze the
   drawing. The drawing thread reads what the worker last saw (position, state, buffering, details, tracks). A new
   stream is created on the drawing thread only when the worker has nothing left (the one before closed: one video
   decoder). A jump or a volume still waiting is replaced by the newer one; a start goes before a waiting volume. Its
   callbacks carry their stream's number: an old stream's late word is ignored. */
enum { Q_DROP = 1, Q_START, Q_PAUSE, Q_SEEK, Q_VOL, Q_TRACK, Q_SUBOFF, Q_SUBON, Q_PLACE, Q_PROBE, Q_TRACKS, Q_READY, Q_RATE };
enum { DURATION = 1, DIMENSIONS = 2, FIRST_START = 1, MANAGED_START = 2, RETRY_START = 4 };
/* Except for the prepared event (pmu), these are owned by the drawing thread. */
static struct {
  int notified, requested, have, letterbox, placeDirty, details, firstFlags;
  double startedAt;
} opening;
static unsigned preparedGen;
static Uint32 preparedAt;
static void *durationOwner; /* pmu. Armed only for an unpositioned cached open. */
static int durationQueued;
typedef struct { int op; void *h; int i, j; } QCmd;
static QCmd q[64]; static int qn, qBusy, qStarted; static pthread_mutex_t qmu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t qcv = PTHREAD_COND_INITIALIZER;
static void *livePl; static int livePrepared; /* under qmu: synced across drop() and host-thread video_pause_now() */
static _Atomic int bgPauseFlag;
static _Atomic unsigned curGen = 1, startFailGen, startDeferredGen, startedGen, audioReadyGen;
static void *volatile polH; static volatile unsigned polGen; /* position every 250 ms, briefly faster on cache-managed opens */
static int startupPolls; /* under qmu */
/* what the worker last read, for the drawing thread */
static pthread_mutex_t pmu = PTHREAD_MUTEX_INITIALIZER;
static struct { unsigned gen, seekId; int posMs, pstate, buf; double at; unsigned infoGen; int have; double dur; int w, h; unsigned trGen; double trAt; int nAud, curAud; VidTrack aud[16]; } pub;
/* the playback speed (0.5-2, 100 = normal): kept over loads, sent to each stream once it plays (the TV's player takes
   it only prepared); a refusal puts it back at 1x and says so once */
static _Atomic int rateWant = 100, rateRefused, rateSent = 100; static double rateAt;
/* LG's rule for a native rate call (share 36): one call per change, the changes of 350 ms as one, never sent again on
   a resume or a playing event, a speed set while paused held until it plays; a new stream starts at 1x (its own) */
static void *q_run(void *a);
static int q_put_locked(int op, void *h, int i, int j) {
  if (!h) return 0;
  if (!qStarted) {
    if (pthread_create(&qThread, NULL, q_run, NULL)) return 0;
    qStarted = 1; pthread_detach(qThread);
  }
  if (op == Q_DROP) {
    /* Purge stale queued commands for this closing handle so teardown runs immediately. */
    int w = 0;
    for (int k = 0; k < qn; k++) if (q[k].h != h || q[k].op == Q_DROP) q[w++] = q[k];
    qn = w;
  } else if (op == Q_SEEK || op == Q_VOL || op == Q_PLACE || op == Q_TRACKS || op == Q_RATE) {
    for (int k = 0; k < qn; k++) if (q[k].op == op && q[k].h == h) {
      q[k].i = i;
      q[k].j = op == Q_TRACKS ? q[k].j | j : j; /* preserve the first scan's diagnostics */
      return 1;
    }
  }
  /* Reserve slot 63 exclusively for Q_DROP so the TV's single HW decoder can never leak. */
  if ((op != Q_DROP && qn >= 63) || qn >= 64) { fprintf(stderr, "[video-tizen] the player's queue is full: %d dropped\n", op); return 0; }
  int at = qn; if (op == Q_START) for (int k = 0; k < qn; k++) if (q[k].op == Q_VOL && q[k].h == h) { at = k; break; } /* (the picture first, its sound a moment after) */
  memmove(q + at + 1, q + at, sizeof(QCmd) * (size_t)(qn - at)); q[at] = (QCmd){ op, h, i, j }; qn++;
  pthread_cond_signal(&qcv);
  return 1;
}
static int q_put(int op, void *h, int i, int j) {
  if (!h) return 0;
  pthread_mutex_lock(&qmu);
  int r = q_put_locked(op, h, i, j);
  pthread_mutex_unlock(&qmu);
  return r;
}
static int q_idle(void) { pthread_mutex_lock(&qmu); int r = !qn && !qBusy; pthread_mutex_unlock(&qmu); return r; }

/* the stream's volume, reached over easeMs (a trailer's sound comes up softly, goes out softly); each new stream starts at 100 */
static double volFrom = 100, volTo = 100, volT0, volMs; static int volSent = -1;
static int startSilent;
static int prepared;
static void vol_apply(int v) { vol = v; if (pl && prepared && P.set_volume && v != volSent) { volSent = v; q_put(Q_VOL, pl, v, 0); } } /* (while it prepares: kept, sent once it starts; the service holds a volume until it is ready, seconds, and everything after it waited) */
void video_set_volume(int pct, int easeMs) { pct = pct < 0 ? 0 : pct > 100 ? 100 : pct; volFrom = vol; volTo = pct; volT0 = now_s(); volMs = easeMs > 0 ? easeMs : 0; if (!volMs) vol_apply(pct); }
static void vol_tick(void) { if (vol == (int)volTo) return; double k = volMs > 0 ? (now_s() - volT0) * 1000.0 / volMs : 1; if (k >= 1) k = 1; vol_apply((int)(volFrom + (volTo - volFrom) * k + 0.5)); }
#define MINE(u) ((unsigned)(uintptr_t)(u) == curGen) /* (a callback of the stream playing now, not of one being closed) */
static void on_prepared(void *u) {
  unsigned gen = (unsigned)(uintptr_t)u;
  Uint32 at = SDL_GetTicks();
  pthread_mutex_lock(&pmu);
  if (gen == curGen && preparedGen != gen) {
    preparedGen = gen; preparedAt = at;
    /* Let the worker overlap this call with the wait for the next UI frame.
       No service calls on this callback. drop() disarms under the same lock
       before queuing destruction. Never acquire pmu while holding qmu. */
    if (durationOwner) {
      durationQueued = q_put(Q_PROBE, durationOwner, (int)gen, DURATION);
      durationOwner = NULL;
    }
  }
  pthread_mutex_unlock(&pmu);
}
static void on_completed(void *u) { if (MINE(u)) evCompleted = 1; }
static void on_error(int code, void *u) { if (MINE(u)) evError = code ? code : -1; }
static void on_buffering(int pct, void *u) { if (MINE(u)) evBuffering = pct; }
/* The service can complete a previous jump after the viewer has already
   sought again. Each jump gets its own token, even within one stream. */
/* The player's own state against what the viewer asked, once nothing sent is still on its way (a poll taken after the
   last command: the worker polls only with its queue empty) and no seek is in progress. A Samsung can ignore a pause
   sent while it seeks and play on, or refuse a resume; it is asked again (each at most every 0.6 s), so the app's
   state stays what the viewer chose and never flickers */
static void play_fix(int ps, double pat) {
  if (!pl || !prepared || seeking || ps < 0 || pat <= ctlAt) return;
  double t = now_s(); if (t - fixAt < 0.6) return;
  if (wantPause && st == VID_PAUSED && ps == PS_PLAYING && P.pause) {
    fixAt = t; ctlAt = t; q_put(Q_PAUSE, pl, 0, 0); if (fixSaid++ < 8) fprintf(stderr, "[video-tizen] the player plays on though paused: paused again\n"); }
  else if (!wantPause && (st == VID_PLAYING || st == VID_BUFFERING) && (ps == PS_PAUSED || ps == PS_READY) && startedGen == curGen && !startWait) {
    fixAt = t; ctlAt = t; q_put(Q_START, pl, (int)curGen, 0); if (fixSaid++ < 8) fprintf(stderr, "[video-tizen] the player stays paused (%d) though playing here: resumed again\n", ps); }
}
static void on_seek(void *u) {
  unsigned token = (unsigned)(uintptr_t)u;
  __atomic_compare_exchange_n(&seekPending, &token, 0, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}
static void queue_seek(int ms) {
  static unsigned next;
  if (!++next) ++next;
  seeking = 1; seekTo = ms / 1000.0; seekAt = now_s(); seekGuardUntil = 0; ctlAt = seekAt;
  __atomic_store_n(&seekPending, next, __ATOMIC_RELEASE);
  if (q_put(Q_SEEK, pl, ms, (int)next)) seekId = next;
  else { seeking = 0; resumeClock = (ResumeClock){0}; } /* continue accepting the old clock */
}

#define SYM(n) (*(void **)&P.n = dlsym(lib, "player_" #n))
static void *find_window(void) {
  if (sbh_native_window()) { fprintf(stderr, "[video-tizen] the host's window\n"); return sbh_native_window(); } /* (the host knows its window: no guessing) */
  void *(*f1)(unsigned) = (void *(*)(unsigned))dlsym(RTLD_DEFAULT, "ecore_wl_window_find");
  void *(*f2)(unsigned) = (void *(*)(unsigned))dlsym(RTLD_DEFAULT, "ecore_wl2_window_find");
  for (unsigned id = 0; id < 64; id++) { void *w = f1 ? f1(id) : NULL; if (!w && f2) w = f2(id); if (w) { fprintf(stderr, "[video-tizen] window %u (%s)\n", id, f1 && f1(id) ? "ecore_wl" : "ecore_wl2"); return w; } }
  return NULL;
}
int video_init(const char *appId) {
  (void)appId;
  const char *names[] = { "libcapi-media-player.so.0", "libcapi-media-player.so", NULL };
  for (int i = 0; names[i] && !lib; i++) lib = dlopen(names[i], RTLD_NOW | RTLD_GLOBAL);
  if (!lib) { fprintf(stderr, "[video-tizen] no media player library: %s\n", dlerror()); return 0; }
  SYM(create); SYM(destroy); SYM(set_uri); SYM(set_ecore_wl_display); SYM(set_display_mode); SYM(set_display_roi_area); SYM(prepare_async); SYM(unprepare);
  SYM(start); SYM(stop); SYM(pause); SYM(set_play_position); SYM(get_play_position); SYM(get_duration); SYM(get_state); SYM(set_completed_cb); SYM(set_error_cb);
  SYM(set_playback_rate); SYM(set_buffering_cb); SYM(get_track_count); SYM(get_track_language_code); SYM(get_current_track); SYM(select_track); SYM(set_volume); SYM(get_video_size);
  SYM(get_streaming_download_progress); SYM(get_codec_info); SYM(set_subtitle_silent);
  SYM(set_streaming_buffering_time);
  *(void **)&P.set_video_roi = dlsym(lib, "player_set_video_roi_area"); if (!P.set_video_roi) SYM(set_video_roi); /* (the source crop: its Tizen name, an older one) */
  fprintf(stderr, "[video-tizen] player library in: create %d prepare %d wl-display %d crop %d\n", !!P.create, !!P.prepare_async, !!P.set_ecore_wl_display, !!P.set_video_roi);
  return P.create && P.set_uri && P.prepare_async && P.start ? 1 : 0;
}


/* Fill / Zoom: a part of the frame (source pixels) shown in a box of the screen; set by video_set_crop, kept until a
   plain window is asked for (each new stream gets it again) */
static int cropOn, csx, csy, csw, csh; static float cdx, cdy, cdw, cdh;
static int cropFull; /* a TV without the source crop: Fill / Zoom as the TV's own "cropped full screen" (the frame kept in proportion, its edges past the screen cut) */
static void place_on(void *h) { /* (the worker) */
  if (!h) return; int sw, sh; screen(&sw, &sh);
  if (cropFull && P.set_display_mode) { TC("set_display_mode", P.set_display_mode(h, DM_CROPPED_FULL)); return; }
  if (cropOn && vW > 0 && vH > 0 && P.set_video_roi && P.set_display_roi_area && P.set_display_mode) {
    TC("set_display_mode", P.set_display_mode(h, DM_DST_ROI)); TC("set_display_roi_area", P.set_display_roi_area(h, (int)cdx, (int)cdy, (int)cdw, (int)cdh));
    TC("set_video_roi", P.set_video_roi(h, (double)csx / vW, (double)csy / vH, (double)csw / vW, (double)csh / vH)); return; }
  if (P.set_video_roi) TC("set_video_roi", P.set_video_roi(h, 0, 0, 1, 1));
  int full = ww >= sw - 1 && wh >= sh - 1 && wx <= 0.5f && wy <= 0.5f;
  if (P.set_display_mode) TC("set_display_mode", P.set_display_mode(h, full ? DM_LETTER_BOX : DM_DST_ROI));
  if (!full && P.set_display_roi_area) TC("set_display_roi_area", P.set_display_roi_area(h, (int)wx, (int)wy, (int)ww, (int)wh));
}
/* Only the duration needed to resolve an unknown bookmark, or dimensions
   required for an existing crop, ever precede start. Publish even a failed
   query so live streams without a duration cannot hang at the gate. */
static void probe(void *h, unsigned gen, int fields) {
  int d = 0, w = 0, height = 0;
  if ((fields & DURATION) && P.get_duration && TC("get_duration", P.get_duration(h, &d))) d = 0;
  if (gen != curGen) return;
  if ((fields & DIMENSIONS) && P.get_video_size && TC("get_video_size", P.get_video_size(h, &w, &height))) w = height = 0;
  pthread_mutex_lock(&pmu);
  if (pub.infoGen != gen) { pub.infoGen = gen; pub.have = 0; }
  if (fields & DURATION) pub.dur = d > 0 ? d / 1000.0 : 0;
  if (fields & DIMENSIONS) { pub.w = w; pub.h = height; }
  pub.have |= fields;
  pthread_mutex_unlock(&pmu);
}
static void tracks_read(void *h, unsigned gen) { /* (the worker) the audio tracks and the one playing */
  int n = 0; VidTrack t[16]; memset(t, 0, sizeof t);
  if (P.get_track_count && TC("get_track_count", P.get_track_count(h, ST_AUDIO, &n)) != 0) n = 0; if (n < 0) n = 0; if (n > 16) n = 16; /* (a count the service gets wrong never reaches a copy's length) */
  for (int i = 0; i < n; i++) {
    if (curGen != gen) return;
    t[i].idx = i; char *c = NULL;
    if (P.get_track_language_code && TC("get_track_language_code", P.get_track_language_code(h, ST_AUDIO, i, &c)) == 0 && c)
      snprintf(t[i].lang, sizeof t[i].lang, "%s", c);
    free(c);
    snprintf(t[i].name, sizeof t[i].name, "%s", t[i].lang[0] ? t[i].lang : "Track");
  }
  if (curGen != gen) return;
  int cur = 0; if (P.get_current_track) TC("get_current_track", P.get_current_track(h, ST_AUDIO, &cur));
  pthread_mutex_lock(&pmu);
  int notify = n && (pub.trGen != gen || !pub.nAud);
  memcpy(pub.aud, t, sizeof t); pub.nAud = n; pub.curAud = cur; pub.trGen = gen; pub.trAt = now_s();
  pthread_mutex_unlock(&pmu);
  if (notify) audioReadyGen = gen;
}
static void *q_run(void *a) { (void)a;
  unsigned appliedSeek = 0;
  int ordinary = 0;
  Uint32 lastSample = 0;
  for (;;) {
    pthread_mutex_lock(&qmu);
    if (!qn) {
      if (polH) {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        /* A slow post-start call can already have used up this interval. */
        int delay = startupPolls && ordinary ? 50 : resume_poll_ms(startupPolls);
        if (startupPolls) {
          Uint32 elapsed = SDL_GetTicks() - lastSample;
          delay = elapsed < (unsigned)delay ? delay - (int)elapsed : 0;
        }
        ts.tv_nsec += delay * 1000000L;
        if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
        if (delay) pthread_cond_timedwait(&qcv, &qmu, &ts);
      } else pthread_cond_wait(&qcv, &qmu);
    }
    QCmd c = { 0, NULL, 0, 0 }; if (qn) { c = q[0]; memmove(q, q + 1, sizeof(QCmd) * (size_t)(--qn)); }
    if (c.op == Q_START) {
      ordinary = !(c.j & MANAGED_START);
      startupPolls = (c.j & FIRST_START) ? (ordinary ? 6 : RESUME_POLL_LIMIT) : 0;
    }
    if (c.op == Q_DROP || c.op == Q_SEEK || c.op == Q_PAUSE) startupPolls = 0;
    int startup = !c.op && polH && startupPolls > 0;
    if (startup) startupPolls--;
    void *ph = polH; unsigned pg = polGen; qBusy = 1; pthread_mutex_unlock(&qmu);
    void *h = c.h; int r;
    switch (c.op) {
      case 0: if (ph) { int ms = 0, s = 0, b0 = 0, b1 = 0, ok = P.get_play_position && TC("get_play_position", P.get_play_position(ph, &ms)) == 0; if (P.get_state) TC("get_state", P.get_state(ph, &s));
          /* A remote progress query can block. Only position and state
             matter during the short burst following a cache-managed open. */
          if (startup) b1 = -1;
          else if (P.get_streaming_download_progress && TC("get_streaming_download_progress", P.get_streaming_download_progress(ph, &b0, &b1)) != 0) b1 = -1;
          lastSample = SDL_GetTicks();
          pthread_mutex_lock(&pmu); pub.posMs = ok ? ms : -1; pub.pstate = s; pub.buf = b1; pub.gen = pg; pub.seekId = appliedSeek; pub.at = now_s(); pthread_mutex_unlock(&pmu); } break;
      case Q_DROP: { appliedSeek = 0; if (sbh_newer()) { if (P.destroy) TC("destroy", P.destroy(h)); break; } /* (the newer TVs: destroy alone, it unprepares itself; the reference found stop and unprepare can hold there) */
        int s = 0; if (P.get_state) TC("get_state", P.get_state(h, &s));
        if (s == PS_PLAYING || s == PS_PAUSED) TC("stop", P.stop(h));
        if (s >= PS_READY && P.unprepare) TC("unprepare", P.unprepare(h));
        if (P.destroy) TC("destroy", P.destroy(h)); break; }
      /* A start the player refuses is fatal only for the stream's first start. Asked again while it already plays (a
         pause it ignored during a seek, then OK once more: the S90F answers 0xfe6c0022) it is done; a resume refused
         otherwise is put right by video_pump from the player's state (play_fix) */
      case Q_START: if ((unsigned)c.i != curGen) break;
        r = TC("start", P.start(h));
        lastSample = SDL_GetTicks();
        if (r) { int s = -1; if (P.get_state) TC("get_state", P.get_state(h, &s));
          if (s == PS_PLAYING) { if (refusedSaid++ < 12) fprintf(stderr, "[video-tizen] start refused (0x%x): the player already plays\n", (unsigned)r); startedGen = (unsigned)c.i; }
          else if (startedGen == (unsigned)c.i) fprintf(stderr, "[video-tizen] resume refused (0x%x, player %d): asked again once it settles\n", (unsigned)r, s);
          else if (s == PS_READY && (c.j & FIRST_START) && !(c.j & RETRY_START) &&
                   __atomic_load_n(&seekPending, __ATOMIC_ACQUIRE)) {
            fprintf(stderr, "[video-tizen] start refused while pre-start seek runs (0x%x): waiting for seek\n", (unsigned)r);
            atomic_store(&startDeferredGen, (unsigned)c.i);
          }
          else { fprintf(stderr, "[video-tizen] the player would not start (0x%x, player %d)\n", (unsigned)r, s); startFailGen = c.i; } }
        else startedGen = (unsigned)c.i; break;
      case Q_PAUSE: if (P.pause) { r = TC("pause", P.pause(h)); if (r && refusedSaid++ < 12) fprintf(stderr, "[video-tizen] pause refused (0x%x): asked again once it settles\n", (unsigned)r); } break;
      case Q_SEEK: appliedSeek = (unsigned)c.j;
        if (P.set_play_position) {
          int sr = TC("set_play_position", P.set_play_position(h, c.i, false, on_seek, (void *)(uintptr_t)appliedSeek));
          if (sr != 0) { fprintf(stderr, "[video-tizen] seek refused (0x%x)\n", (unsigned)sr); on_seek((void *)(uintptr_t)appliedSeek); }
        } break;
      case Q_VOL: if (P.set_volume) TC("set_volume", P.set_volume(h, c.i / 100.0f, c.i / 100.0f)); break;
      case Q_RATE: { int r2 = P.set_playback_rate ? TC("set_playback_rate", P.set_playback_rate(h, c.i / 100.0f)) : -1;
        if (r2) { atomic_store(&rateWant, 100); atomic_store(&rateSent, 100); atomic_store(&rateRefused, 1); fprintf(stderr, "[video-tizen] speed %.2fx refused (%d): 1x again\n", c.i / 100.0, r2); } else fprintf(stderr, "[video-tizen] speed %.2fx\n", c.i / 100.0); break; }
      case Q_TRACK: if (P.select_track) TC("select_track", P.select_track(h, c.i, c.j)); break;
      case Q_SUBOFF: if (P.set_subtitle_silent) TC("set_subtitle_silent", P.set_subtitle_silent(h, 1)); break;
      case Q_SUBON: if (P.select_track) TC("select_track", P.select_track(h, ST_TEXT, c.i)); if (P.set_subtitle_silent) TC("set_subtitle_silent", P.set_subtitle_silent(h, 0)); break;
      case Q_PLACE: place_on(h); break;
      case Q_READY: /* Critical volume cannot be overtaken by Q_START as Q_VOL can. */
        if (c.j) place_on(h);
        if (c.i >= 0 && P.set_volume) TC("set_volume", P.set_volume(h, c.i / 100.0f, c.i / 100.0f));
        break;
      case Q_PROBE:
        if (curGen == (unsigned)c.i && startFailGen != (unsigned)c.i) probe(h, (unsigned)c.i, c.j);
        break;
      case Q_TRACKS:
        if (curGen != (unsigned)c.i) break;
        tracks_read(h, (unsigned)c.i);
#ifdef SB_TPK_NETLOG
        /* The native codec names are diagnostics only. */
        if (c.j && curGen == (unsigned)c.i) {
          char *ac = NULL, *vc = NULL;
          if (P.get_codec_info) TC("get_codec_info", P.get_codec_info(h, &ac, &vc));
          fprintf(stderr, "[video-tizen] codecs: audio %s, video %s\n", ac ? ac : "?", vc ? vc : "?");
          free(ac); free(vc);
          STAGE("details_done"); traceGen = 0;
        }
#endif
        break; }
    pthread_mutex_lock(&qmu); qBusy = 0; pthread_mutex_unlock(&qmu); }
  return NULL; }
static void drop(void) {
  if (!pl) return;
  pthread_mutex_lock(&pmu);
  curGen++; durationOwner = NULL; durationQueued = 0;
  pthread_mutex_unlock(&pmu);
  atomic_store(&startDeferredGen, 0);
  __atomic_store_n(&seekPending, 0, __ATOMIC_RELEASE);
#ifdef SB_TPK_NETLOG
  traceGen = 0;
#endif
  resumeBoosted = 0;
  pthread_mutex_lock(&qmu);
  livePl = NULL; livePrepared = 0; polH = NULL;
  atomic_store(&bgPauseFlag, 0);
  q_put_locked(Q_DROP, pl, 0, 0);
  pthread_mutex_unlock(&qmu);
  pl = NULL; prepared = 0;
}
/* The TV's player follows no redirect (a debrid link answers with one): the final address is found first, on a worker
   thread (the first byte asked for, every hop's Location read), then the player is given it */
/* rsGen, rsDone, rsOut and rsStart under rsMu: a lookup's answer counts only while it is the newest (rsGen), and the
   check and the write are one step (checked apart, an older lookup could mark itself done just after a newer open
   began and the newer answer was then thrown away: the stream stayed loading) */
static pthread_mutex_t rsMu = PTHREAD_MUTEX_INITIALIZER; static int rsGen, rsDone, rsActive; static char rsOut[4096]; static int rsStart;
static void rs_cancel(void) { pthread_mutex_lock(&rsMu); rsGen++; rsDone = 0; rsActive = 0; pthread_mutex_unlock(&rsMu); } /* (any lookup still running: its answer ignored) */
typedef struct { char cur[4096], last[4096], in[4096]; int status, gen, startMs; Uint32 t0; } RsHop; /* (each lookup its own: an older one may still be running) */
static void rs_hdr(const char *line, void *ud) {
  RsHop *h = ud; int code;
  if (sscanf(line, "HTTP/%*s %d", &code) == 1) { h->status = code; return; }
  if (strncasecmp(line, "Location:", 9)) return;
  const char *v = line + 9; while (*v == ' ') v++; char loc[4096]; snprintf(loc, sizeof loc, "%s", v); loc[strcspn(loc, "\r\n")] = 0; if (!loc[0]) return;
  char abs_[4096];
  if (!strncmp(loc, "http://", 7) || !strncmp(loc, "https://", 8)) snprintf(abs_, sizeof abs_, "%s", loc);
  else if (loc[0] == '/') { const char *q = strstr(h->cur, "://"); const char *e = q ? strchr(q + 3, '/') : NULL; int n = e ? (int)(e - h->cur) : (int)strlen(h->cur); snprintf(abs_, sizeof abs_, "%.*s%s", n, h->cur, loc); }
  else { char *sl = strrchr(h->cur, '/'); int n = sl ? (int)(sl - h->cur) + 1 : (int)strlen(h->cur); snprintf(abs_, sizeof abs_, "%.*s%s", n, h->cur, loc); }
  snprintf(h->last, sizeof h->last, "%s", abs_); snprintf(h->cur, sizeof h->cur, "%s", abs_);
}
/* the final address is known once its first bytes come: the download stops there (0 stops it; a live stream that does
   not keep to the one byte asked for never ends by itself). While none has come (its progress calls, p NULL), it goes
   on, 10 s at the most: the stream is then handed to the player as it is */
static int rs_sink(const unsigned char *p, size_t n, void *ud) { RsHop *h = ud; if (p && n) return 0; return SDL_GetTicks() - h->t0 < 10000; }
static void *rs_thread(void *a) {
  RsHop *h = a; Uint32 t0 = SDL_GetTicks(); h->t0 = t0; int r = net_pipe_sync(h->in, "Range: bytes=0-0", 0, rs_hdr, rs_sink, h, 8);
  pthread_mutex_lock(&rsMu);
  if (h->gen == rsGen) { snprintf(rsOut, sizeof rsOut, "%s", h->last[0] ? h->last : h->in); rsStart = h->startMs; rsDone = h->gen; rsActive = 0;
    fprintf(stderr, "[video-tizen] resolved in %u ms (%s, status %d)\n", (unsigned)(SDL_GetTicks() - t0), h->last[0] ? "redirected" : "direct", r); }
  pthread_mutex_unlock(&rsMu);
  free(h); return NULL;
}
static char deferUrl[4096]; static int deferMs, deferOn, isLiveSrc, nextLive; /* (a stream waiting for the worker to close the one before) */
static int has_ci(const char *hay, const char *needle) {
  if (!hay || !needle || !*needle) return 0;
  size_t nl = strlen(needle);
  for (const char *p = hay; *p; p++) {
    size_t i = 0;
    while (i < nl && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) i++;
    if (i == nl) return 1;
  }
  return 0;
}
/* Progressive VOD streams (non-live, non-HLS/DASH, non-converted). */
static int is_progressive_vod(const char *u) {
  if (!u || !*u || isLiveSrc || timedBase[0]) return 0;
  if (has_ci(u, ".m3u8") || has_ci(u, ".mpd") || has_ci(u, ".ism/manifest")) return 0;
  return 1;
}
static double (*initialPosition)(void);
static void start_player(const char *u, int startMs);
static void open_url(const char *u, int startMs) {
  resumeClock = (ResumeClock){0}; resumeBoosted = 0; fixAt = ctlAt = 0; fixSaid = 0; refusedSaid = 0;
  rs_cancel(); /* (a lookup of the stream before, still running: never started over this one) */
  drop(); deferOn = 0; st = VID_LOADING; err[0] = 0; posSec = startMs > 0 ? startMs / 1000.0 : 0; posAt = 0; timeFloor = -1; bufAt = bufPos = 0; lastBufPct = -1; durSec = 0; liveShown = 0; seeking = 0; pendingSeekMs = startMs > 0 ? startMs : -1; /* (the new stream from its open: while it waits for the one before to close, nothing of that one shows as its: its live picture made the player resume early, and the start wiped that jump) */
  if ((!strncmp(u, "http://", 7) || !strncmp(u, "https://", 8)) && !strstr(u, "://127.0.0.1") && !strstr(u, "://localhost")) {
    RsHop *h = calloc(1, sizeof *h);
    if (h) { pthread_mutex_lock(&rsMu); h->gen = ++rsGen; rsDone = 0; rsActive = 1; pthread_mutex_unlock(&rsMu); h->startMs = startMs; snprintf(h->in, sizeof h->in, "%s", u); snprintf(h->cur, sizeof h->cur, "%s", u);
      pthread_t t; if (pthread_create(&t, NULL, rs_thread, h) == 0) { pthread_detach(t); return; }
      pthread_mutex_lock(&rsMu); if (h->gen == rsGen) rsActive = 0; pthread_mutex_unlock(&rsMu);
      free(h); }
  }
  start_player(u, startMs);
}
static void start_player(const char *u, int startMs) {
  drop(); if (!q_idle() || sbh_clip_open()) { snprintf(deferUrl, sizeof deferUrl, "%s", u); deferMs = startMs; deferOn = 1; st = VID_LOADING; err[0] = 0; posSec = startMs > 0 ? startMs / 1000.0 : 0; durSec = 0; return; } deferOn = 0;
  atomic_store(&rateSent, 100); atomic_store(&startDeferredGen, 0); tGen++; startWait = 0; audioUnsup = 0; evCompleted = evError = 0; evBuffering = -1; prepared = 0; seeking = 0; seekId = 0; seekGuardUntil = 0; liveShown = 0; err[0] = 0; setWin = 0;
  memset(&opening, 0, sizeof opening);
  audioReadyGen = 0;
#ifdef SB_TPK_NETLOG
  traceOrigin = SDL_GetTicks(); traceGen = curGen;
  const char *path = !strncmp(u, "http://127.0.0.1:", 17) ? strchr(u + 17, '/') : NULL;
  STAGE(!path ? "remote" : !strncmp(path, "/vcp/", 5) ? "cache" :
        !strncmp(path, "/h/", 3) ? "conversion" : !strncmp(path, "/s/", 3) ? "proxy" : "loopback");
#endif
  posSec = pendingSeekMs > 0 ? pendingSeekMs / 1000.0 : startMs > 0 ? startMs / 1000.0 : 0; posAt = 0; timeFloor = -1; bufAt = bufPos = 0; lastBufPct = -1; durSec = 0; if (startMs > 0) pendingSeekMs = startMs; vW = vH = 0; /* (a jump asked before it started is kept) */
  if (!lib || !P.create) { st = VID_ERROR; snprintf(err, sizeof err, "no media player on this TV"); return; }
  /* (created here, the worker idle: nothing of ours ahead of these in the player service) */
  if (TC("create", P.create(&pl)) != 0 || !pl) { st = VID_ERROR; snprintf(err, sizeof err, "the player could not be created"); pl = NULL; return; }
  pthread_mutex_lock(&qmu); livePl = pl; livePrepared = 0; pthread_mutex_unlock(&qmu);
  atomic_store(&bgPauseFlag, 0);
  if (!win) win = find_window();
  TC("set_uri", P.set_uri(pl, u));
  if (P.set_streaming_buffering_time && is_progressive_vod(u)) {
    int br = TC("set_streaming_buffering_time", P.set_streaming_buffering_time(pl, 3000, 0));
    if (br) fprintf(stderr, "[video-tizen] streaming buffering time refused (%d)\n", br);
  }
  void *g = (void *)(uintptr_t)curGen;
  if (P.set_completed_cb) TC("set_completed_cb", P.set_completed_cb(pl, on_completed, g));
  if (P.set_error_cb) TC("set_error_cb", P.set_error_cb(pl, on_error, g));
  if (P.set_buffering_cb) TC("set_buffering_cb", P.set_buffering_cb(pl, on_buffering, g));
  { int sw, sh; screen(&sw, &sh); if (P.set_ecore_wl_display && win) { int r = TC("set_ecore_wl_display", P.set_ecore_wl_display(pl, DT_OVERLAY, win, 0, 0, sw, sh)); fprintf(stderr, "[video-tizen] display on the window: %d\n", r); setWin = 1; } }
  if (startSilent) { vol = 0; volFrom = volTo = 0; volMs = 0; } /* (a film held for its previews: its sound never starts before it does) */
  /* Record success. A failed early display mode still needs a prepared-state retry. */
  if (sbh_newer()) {
    opening.letterbox = P.set_display_mode && TC("set_display_mode", P.set_display_mode(pl, DM_LETTER_BOX)) == 0;
    volSent = -1;
  }
  else { place_on(pl); /* (its place and crop, before it prepares: the worker idle) */
    if (P.set_volume) TC("set_volume", P.set_volume(pl, vol / 100.0f, vol / 100.0f)); volSent = vol; }
  { static int said; if (said < 3) { said++; sbh_trace("player", "prepare"); } }
  int r = TC("prepare_async", P.prepare_async(pl, on_prepared, g));
  STAGE("prepare_return");
  if (!r && initialPosition && pendingSeekMs < 0 && P.set_play_position && P.get_duration) {
    pthread_mutex_lock(&pmu);
    /* A synchronous callback has already published its generation. In that
       case startup_pump issues the query once the native call returns. */
    if (preparedGen != curGen) durationOwner = pl;
    pthread_mutex_unlock(&pmu);
  }
  fprintf(stderr, "[video-tizen] prepare %s -> %d\n", !strncmp(u, "http://127.0.0.1:", 17) ? "loopback" : "remote", r);
  evLoadAt = now_s(); evBufOn = 0; fprintf(stderr, "[video] ev load %s\n", r ? "refused" : "sent"); /* (the event lines in the webOS shape: one timeline on every TV) */
  st = r == 0 ? VID_LOADING : VID_ERROR; if (r) snprintf(err, sizeof err, "the player refused the stream (%d)", r);
}

void video_set_next_live(int on) { nextLive = !!on; }
void video_set_live(int on) { isLiveSrc = !!on; }
void video_live_rejoin(void) { if (curUrl[0]) open_url(curUrl, 0); }
void video_load_resume(const char *u, double (*position)(void)) {
  if (!u) return;
  initialPosition = position; viaApp = 0; isLiveSrc = nextLive; nextLive = 0; volFrom = volTo = 100; vol = 100; volSent = -1;
  snprintf(curUrl, sizeof curUrl, "%s", u); timedBase[0] = 0; timedFrom = 0; timedSeekWant = 0; wantPause = 0; open_url(curUrl, 0);
}
void video_load(const char *u) { video_load_resume(u, NULL); }
void video_load_timed(const char *base, double durSec_) {
  initialPosition = NULL; isLiveSrc = nextLive; nextLive = 0;
  if (!base) return; viaApp = 0; volFrom = volTo = 100; vol = 100; volSent = -1; snprintf(timedBase, sizeof timedBase, "%s", base); timedDur = durSec_; timedFrom = 0; timedSeekWant = 0; wantPause = 0;
  snprintf(curUrl, sizeof curUrl, "%s", base); open_url(curUrl, 0);
}
void video_unload(void) { timedSeekWant = 0; initialPosition = NULL; isLiveSrc = 0; nextLive = 0; rs_cancel(); drop(); deferOn = 0; st = VID_IDLE; curUrl[0] = 0; liveShown = 0; timeFloor = -1; bufAt = bufPos = 0; lastBufPct = -1; }
void video_start_silent(int on) { startSilent = on; } /* the next loads start at volume 0 (previews first: pw_end brings it up) */
void video_play(void) {
  wantPause = 0; ctlAt = now_s();
  pthread_mutex_lock(&qmu);
  atomic_store(&bgPauseFlag, 0);
  if (pl && prepared) {
    if (q_put_locked(Q_START, pl, (int)curGen, opening.firstFlags)) opening.firstFlags = 0;
    st = VID_PLAYING;
  }
  pthread_mutex_unlock(&qmu);
}
void video_pause(void) {
  resumeClock = (ResumeClock){0}; wantPause = 1; startWait = 0; ctlAt = now_s();
  pthread_mutex_lock(&qmu);
  atomic_store(&bgPauseFlag, 0);
  if (pl && prepared && P.pause) { q_put_locked(Q_PAUSE, pl, 0, 0); st = VID_PAUSED; }
  pthread_mutex_unlock(&qmu);
}
void video_seek(double s) {
  resumeClock = (ResumeClock){0}; /* user seek or correction: use the normal transition */
  timeFloor = -1;
  if (s < 0) s = 0;
  if (timedBase[0]) { char u[4200]; snprintf(u, sizeof u, "%s%st=%.0f", timedBase, strchr(timedBase, '?') ? "&" : "?", s); timedFrom = s; snprintf(curUrl, sizeof curUrl, "%s", u);
    /* (revision 13: each seek reopens this stream, and the converter starts again at that moment. Seeks pressed in quick
       succession opened one stream after another before any was ready, and the TV's player failed. The old one stops
       now; the new one opens once the seeks have stopped for 0.4 s) */
    rs_cancel(); drop(); deferOn = 0; st = VID_LOADING; err[0] = 0; liveShown = 0; seeking = 0; posSec = 0; timedSeekWant = 1; timedSeekAt = now_s(); return; }
  posSec = s; posAt = now_s();
  /* (to the nearest millisecond: a keyframe's time cut short, 1353.433 as 1353432, is just before it, and the TV
     landed on the keyframe before; the cache fetches ahead at the keyframe itself) */
  if (!pl || !prepared) {
    pendingSeekMs = (int)(s * 1000 + 0.5);
    pthread_mutex_lock(&pmu); durationOwner = NULL; pthread_mutex_unlock(&pmu);
    return;
  }
  if (P.set_play_position) queue_seek((int)(s * 1000 + 0.5));
}
double video_time(void) {
  double t = posSec;
  if (st == VID_PLAYING && posAt > 0 && !seeking) {
    double d = now_s() - posAt;
    if (d > 0) {
      int r = atomic_load(&rateSent);
      if (r > 0 && r != 100) d *= r / 100.0;
      if (d > 0.5) d = 0.5; /* hold at +0.5 s instead of snapping back -1.0 s on a late poll */
      t += d;
    }
  }
  if (!seeking && st != VID_LOADING && st != VID_IDLE && timeFloor >= 0 && t < timeFloor && timeFloor - t < 2.5)
    t = timeFloor;
  if (!seeking && st != VID_LOADING && st != VID_IDLE && (timeFloor < 0 || t > timeFloor))
    timeFloor = t;
  return t + (timedBase[0] ? timedFrom : 0);
}
double video_duration(void) { return timedBase[0] ? timedDur : durSec; }
double video_buffered_end(void) { if (pl && prepared && durSec > 0) { pthread_mutex_lock(&pmu); int b = pub.gen == curGen && pub.seekId == seekId ? pub.buf : -1; pthread_mutex_unlock(&pmu); if (b > 0) return durSec * b / 100.0; } return video_time(); }
VidState video_state(void) { return (VidState)atomic_load(&st); }
const char *video_error(void) { return err; }
int video_live(void) { return liveShown; }
int video_resume_moving(void) {
  return pl && prepared && st == VID_PLAYING && !seeking && resumeClock.moving &&
         now_s() - resumeClock.previousAt < 0.35;
}
int video_has_media(void) { return pl != NULL && prepared; }
int video_resolving(void) {
  pthread_mutex_lock(&rsMu);
  int r = rsActive;
  pthread_mutex_unlock(&rsMu);
  return r;
}
int video_settling(void) { return seeking; }
int video_width(void) { return vW; }
int video_height(void) { return vH; }
double video_fps(void) { return 0; }
int video_hdr(char *out, int cap) { if (cap > 0 && out) out[0] = 0; return 0; }

/* the audio tracks as the worker last read them (after the stream prepared, and again at most every 5 s when asked) */
static int curAudPick = -1; static unsigned curAudPickGen;
int video_audio_tracks(VidTrack *out, int max) {
  if (!pl || !prepared) return 0;
  pthread_mutex_lock(&pmu);
  int scanned = pub.trGen == curGen;
  int n = scanned ? pub.nAud : 0;
  if (n > max) n = max;
  if (n < 0) n = 0;
  if (n) memcpy(out, pub.aud, (size_t)n * sizeof *out);
  int stale = scanned && now_s() - pub.trAt > 5;
  pthread_mutex_unlock(&pmu);
  /* The first scan belongs to the startup scheduler. Reading an empty list
     while it runs must never enqueue another scan ahead of a position poll. */
  if (stale) q_put(Q_TRACKS, pl, (int)curGen, 0);
  return n; }
int video_take_audio_ready(void) {
  return pl && prepared && audioReadyGen == curGen && atomic_exchange(&audioReadyGen, 0) == curGen;
}
int video_audio_current(void) { if (!pl || !prepared) return 0; if (curAudPickGen == curGen && curAudPick >= 0) return curAudPick; pthread_mutex_lock(&pmu); int c = pub.trGen == curGen ? pub.curAud : 0; pthread_mutex_unlock(&pmu); return c; }
void video_select_audio(int idx) { if (pl && prepared && P.select_track) { q_put(Q_TRACK, pl, ST_AUDIO, idx); curAudPick = idx; curAudPickGen = curGen; if (opening.details) q_put(Q_TRACKS, pl, (int)curGen, 0); } tGen++; } /* (the pick known at once: the player is told by the worker) */
int video_text_tracks(VidTrack *out, int max) { (void)out; (void)max; return 0; } /* (none the TV draws: its player hands a subtitle's text to a callback and draws nothing itself, so a track handed to it went blank; the app reads and draws the file's own) */
void video_select_text(int idx) { if (!pl || !prepared) return; q_put(idx < 0 ? Q_SUBOFF : Q_SUBON, pl, idx, 0); }
static void request_place(void) {
  if (!pl) return;
  if (prepared) q_put(Q_PLACE, pl, 0, 0);
  else opening.placeDirty = 1; /* Do not send IPC while the player prepares. */
}
void video_set_window(float x, float y, float w, float h) {
  int sw, sh; screen(&sw, &sh); if (x < 0) x = 0; if (y < 0) y = 0; if (w > sw) w = (float)sw; if (h > sh) h = (float)sh;
  if (x == wx && y == wy && w == ww && h == wh && !cropOn && !cropFull) return; wx = x; wy = y; ww = w; wh = h; cropOn = 0; cropFull = 0; request_place();
}
VidPlaneCaps video_plane_caps(void) { VidPlaneCaps c = { 0, 0, 0, 1 }; return c; }
int video_partial_plane(void) { return P.set_display_roi_area != NULL; }
int video_set_crop(int sx, int sy, int sw, int sh, float dx, float dy, float dw, float dh) {
  if (!P.set_video_roi || !P.set_display_roi_area || sw <= 0 || sh <= 0) { /* no source crop on this TV (a 2018 set's player has none): */
    int scw, sch; screen(&scw, &sch);
    if (P.set_display_mode && sw > 0 && sh > 0 && dx <= 0.5f && dy <= 0.5f && dw >= scw - 1 && dh >= sch - 1) { /* a picture past the screen: the TV's own cropped full screen */
      if (!cropFull) fprintf(stderr, "[video-tizen] no source crop on this TV: its own cropped full screen instead\n");
      cropFull = 1; cropOn = 0; wx = 0; wy = 0; ww = (float)scw; wh = (float)sch; request_place(); return 1; }
    return 0; } /* (else the caller keeps the picture whole) */
  cropFull = 0; cropOn = 1; csx = sx; csy = sy; csw = sw; csh = sh; cdx = dx; cdy = dy; cdw = dw; cdh = dh; request_place();
  fprintf(stderr, "[video-tizen] crop %d,%d %dx%d of %dx%d into %.0f,%.0f %.0fx%.0f\n", sx, sy, sw, sh, vW, vH, dx, dy, dw, dh); return 1;
}
void video_set_surface(int w, int h) { (void)w; (void)h; }
int video_audio_unsupported(void) { return audioUnsup; } /* (the TV refused the file's sound: its error 0x..2e) */
int video_edge_colors(uint32_t *out4) { (void)out4; return 0; }

/* Called with pmu locked. Keep duration and the position that can first
   expose video_live() coherent. The one-shot Trakt resume uses both. */
static void accept_probe(void) {
  if (pub.infoGen != curGen) return;
  int added = pub.have & ~opening.have;
  if (added & DURATION) durSec = pub.dur;
  if (added & DIMENSIONS) { vW = pub.w; vH = pub.h; }
  opening.have |= added;
}
static void startup_error(void) {
  st = VID_ERROR;
  snprintf(err, sizeof err, "the player could not queue startup");
}
static void startup_pump(void) {
  pthread_mutex_lock(&pmu);
  if (preparedGen != curGen) { pthread_mutex_unlock(&pmu); return; }
  if (durationQueued) opening.requested |= DURATION;
  accept_probe();
#ifdef SB_TPK_NETLOG
  Uint32 at = preparedAt;
#endif
  pthread_mutex_unlock(&pmu);
  if (!opening.notified) {
    startup_stage("prepared_callback", at, 0);
    STAGE("prepared_pump");
    opening.notified = 1;
  }
  /* Resolve the bookmark on the UI thread only when it needs duration.
     An explicit seek (including zero) always wins, even during a probe. */
  int managed = initialPosition != NULL;
  int need = managed && pendingSeekMs < 0 && P.set_play_position ? DURATION : 0;
  if (cropOn) need |= DIMENSIONS;
  int missing = need & ~opening.have;
  if (missing) {
    int request = missing & ~opening.requested;
    if (request) {
      if (!q_put(Q_PROBE, pl, (int)curGen, request)) { startup_error(); return; }
      opening.requested |= request;
    }
    return;
  }
  if ((need & DURATION) && durSec > 0) {
    double t = initialPosition();
    if (t > 0 && t < durSec && t < 2147483) {
      pendingSeekMs = (int)(t * 1000 + 0.5); posSec = t;
      resumeClock.targetMs = pendingSeekMs;
      resumeClock.coldStart = 0;
    }
  }
  initialPosition = NULL;
  int sw, sh; screen(&sw, &sh);
  int full = !cropOn && !cropFull && ww >= sw - 1 && wh >= sh - 1 && wx <= .5f && wy <= .5f;
  int place = sbh_newer() ? !opening.letterbox || !full : opening.placeDirty || cropOn;
  int level = vol != volSent && vol < 100 && P.set_volume ? vol : -1;
  if (place || level >= 0) {
    if (!q_put(Q_READY, pl, level, place)) { startup_error(); return; }
    if (level >= 0) volSent = level;
  }
  prepared = 1; tGen++;
  pthread_mutex_lock(&qmu); livePrepared = 1; pthread_mutex_unlock(&qmu);
  if (pendingSeekMs > 0 && P.set_play_position) queue_seek(pendingSeekMs);
  else if (pendingSeekMs < 0 && !wantPause && is_progressive_vod(curUrl)) {
    resumeClock.coldStart = 1;
    resumeClock.targetMs = 0;
  }
  pendingSeekMs = -1;
  opening.firstFlags = FIRST_START | (managed ? MANAGED_START : 0);
  if (!wantPause) {
    STAGE("start_queued");
    if (!q_put(Q_START, pl, (int)curGen, opening.firstFlags)) { startup_error(); return; }
    opening.firstFlags = 0;
    startWait = 1;
  } else st = VID_PAUSED;
  int later = (DURATION | DIMENSIONS) & ~opening.requested;
  if (later && !q_put(Q_PROBE, pl, (int)curGen, later)) { startup_error(); return; }
  /* The worker may have drained the entire queue by now. Arm polling and
     wake it in the same critical section so that no first sample is lost. */
  pthread_mutex_lock(&qmu);
  polH = pl; polGen = curGen;
  pthread_cond_signal(&qcv);
  pthread_mutex_unlock(&qmu);
  posAt = now_s();
  static int said; if (said < 3) { said++; sbh_trace("player", "prepared"); }
}

/* Keep slow optional queries behind the first real movement. A paused
   player or a service without position reports must still get its tracks. */
static void startup_details(void) {
  if (!prepared || opening.details || st == VID_ERROR || st == VID_ENDED) return;
  if (st != VID_PAUSED) {
    if (startedGen != curGen) return;
    if (!opening.startedAt) opening.startedAt = now_s();
    if ((!liveShown || resumeClock.targetMs || resumeClock.coldStart || seeking) && now_s() - opening.startedAt < 1) return;
  }
  if (volSent != vol && P.set_volume) vol_apply(vol);
  opening.details = q_put(Q_TRACKS, pl, (int)curGen, 1);
  if (opening.details) fprintf(stderr, "[video-tizen] prepared: %dx%d, %.0f s (post-start metadata)\n", vW, vH, durSec);
}

void video_pump(void) {
  if (atomic_exchange(&bgPauseFlag, 0) && pl && prepared && (st == VID_PLAYING || st == VID_BUFFERING)) {
    resumeClock = (ResumeClock){0}; st = VID_PAUSED; wantPause = 1; startWait = 0; ctlAt = now_s();
  }
  vol_tick();
  if (timedSeekWant && now_s() - timedSeekAt >= 0.4) { timedSeekWant = 0; if (timedBase[0] && curUrl[0]) open_url(curUrl, 0); }
  { int rw = atomic_load(&rateWant); if (pl && prepared && rw != atomic_load(&rateSent) && st == VID_PLAYING && now_s() - rateAt >= 0.35) { atomic_store(&rateSent, rw); q_put(Q_RATE, pl, rw, 0); } } /* (the speed: once a change, playing) */
  { char u[4096]; int take = 0, sm = 0; pthread_mutex_lock(&rsMu); if (rsDone && rsDone == rsGen) { snprintf(u, sizeof u, "%s", rsOut); sm = rsStart; rsDone = 0; take = 1; } pthread_mutex_unlock(&rsMu);
    if (take && !timedSeekWant) start_player(u, sm); }
  if (deferOn && q_idle() && !sbh_clip_open()) { char u[4096]; snprintf(u, sizeof u, "%s", deferUrl); deferOn = 0; start_player(u, deferMs); } /* (the stream before is closed: this one starts) */
  if (!pl) return;
  if (startFailGen && (unsigned)startFailGen == curGen) { startFailGen = 0; st = VID_ERROR; snprintf(err, sizeof err, "the player would not start"); return; }
  if (evError) { int e = evError; evError = 0; unsigned c = (unsigned)e & 0xff;
    /* a secure stream the TV's player won't open (not a format it can't play: its own TLS and certificates are the
       TV's, years old; a newer certificate chain is refused): once more through the app's own connection, the same
       moment, served on this device */
    if (!viaApp && !timedBase[0] && !strncmp(curUrl, "https://", 8) && c != 0x2e && c != 0x2f && c != 0x24) { char u[4200];
      if (hproxy_url(curUrl, NULL, NULL, u, sizeof u)) { viaApp = 1; double at = posSec; fprintf(stderr, "[video-tizen] error 0x%x on a secure stream: once more through the app's own connection\n", (unsigned)e); snprintf(curUrl, sizeof curUrl, "%s", u); open_url(curUrl, at > 1 ? (int)(at * 1000 + 0.5) : 0); return; } }
    st = VID_ERROR;
    /* in the words the player reads on webOS ("200": the sound this TV can't decode, "203": a picture or a format it can't) */
    audioUnsup = c == 0x2e;
    if (c == 0x2e) snprintf(err, sizeof err, "200 audio codec not supported (0x%x)", (unsigned)e);
    else if (c == 0x2f || c == 0x24) snprintf(err, sizeof err, "203 video codec or format not supported (0x%x)", (unsigned)e);
    else snprintf(err, sizeof err, "the TV's player stopped (0x%x)", (unsigned)e);
    { static int said; if (said < 3) { said++; char d[48]; snprintf(d, sizeof d, "error 0x%x", (unsigned)e); sbh_trace("player", d); } }
    fprintf(stderr, "[video-tizen] error 0x%x: %s\n", (unsigned)e, err); fprintf(stderr, "[video] ev error 0x%x after %.1f s\n", (unsigned)e, now_s() - evLoadAt); return; }
  if (!prepared && st == VID_LOADING) startup_pump();
  if (st == VID_ERROR) return;
  if (startWait && startedGen == curGen) { startWait = 0; if (st == VID_LOADING) st = VID_PLAYING; }
  if (seeking && !__atomic_load_n(&seekPending, __ATOMIC_ACQUIRE)) {
    /* Accept completion even on services without a position getter. Some
       report the old position for another poll or two after completion. */
    seeking = 0; posAt = now_s(); seekGuardUntil = posAt + .6;
    fprintf(stderr, "[video-tizen] seek done\n");
  }
  if (!seeking && !wantPause && atomic_load(&startDeferredGen) == curGen) {
    atomic_store(&startDeferredGen, 0);
    if (!q_put(Q_START, pl, (int)curGen, FIRST_START | MANAGED_START | RETRY_START)) { startup_error(); return; }
    startWait = 1;
  }
  if (evCompleted) { evCompleted = 0; st = VID_ENDED; return; }
  int b = evBuffering; static int lastB = -2; if (b != lastB && (b < 0 || b % 25 == 0 || b >= 100)) { fprintf(stderr, "[video-tizen] buffering %d%%\n", b); } lastB = b;
  int ps = -1, pms = 0; double pat = 0;
  pthread_mutex_lock(&pmu);
  if (prepared) accept_probe();
  if (pub.gen == curGen && pub.seekId == seekId) { ps = pub.pstate; pms = pub.posMs; pat = pub.at; }
  pthread_mutex_unlock(&pmu);
  startup_details();
  { static double lastLog; static VidState lastSt = VID_IDLE; double tn = now_s(); if (st != lastSt || (seeking && tn - lastLog > 5)) { fprintf(stderr, "[video-tizen] state %d (player %d)%s at %.1f s\n", st, ps, seeking ? ", seeking" : "", posSec); lastSt = st; lastLog = tn; } }
  play_fix(ps, pat);
  if (prepared && st != VID_PAUSED && st != VID_ENDED && st != VID_ERROR) {
    if (b >= 0 && b < 100) {
      if (st != VID_BUFFERING) { bufAt = now_s(); bufPos = posSec; lastBufPct = b; }
      else if (b != lastBufPct) { bufAt = now_s(); lastBufPct = b; }
      st = VID_BUFFERING;
    } else if (b >= 100 || st == VID_BUFFERING) {
      if (b >= 100) {
        evBuffering = -1;
        lastBufPct = -1;
        /* Re-arm the fast 40 ms poll burst once right when buffering ends so
           retained-resume motion is confirmed immediately instead of having
           exhausted the poll budget while the TV was still buffering. */
        if ((resumeClock.targetMs > 0 || resumeClock.coldStart) && !resumeBoosted) {
          resumeBoosted = 1;
          pthread_mutex_lock(&qmu); startupPolls = RESUME_POLL_LIMIT; pthread_cond_signal(&qcv); pthread_mutex_unlock(&qmu);
        }
      }
      if (st == VID_BUFFERING) posAt = now_s();
      st = VID_PLAYING;
    }
  }
  double t = now_s();
  if (seeking && t - seekAt > 10) {
    seeking = 0;
    if (!wantPause && atomic_load(&startDeferredGen) == curGen) {
      atomic_store(&startDeferredGen, 0);
      if (!q_put(Q_START, pl, (int)curGen, FIRST_START | MANAGED_START | RETRY_START)) { startup_error(); return; }
      startWait = 1;
    }
  }
  if (st != VID_PLAYING || seeking) resumeClock.previousMs = resumeClock.moving = 0;
  if (prepared && pat > lastPollAt) { lastPollAt = pat; double s = pms / 1000.0;
    if (s >= 0 && (seeking || seekGuardUntil)) {
      /* A failed sample (-1 ms) cannot settle a jump to the beginning.
         A distant keyframe is authoritative after the short callback guard. */
      if (fabs(s - seekTo) < 4 || (seekGuardUntil && pat >= seekGuardUntil)) {
        if (seeking) fprintf(stderr, "[video-tizen] seek reached %.1f s\n", s);
        seeking = 0; seekGuardUntil = 0; timeFloor = -1; bufPos = s;
      } else s = -1;
    }
    if (resumeClock.targetMs || resumeClock.coldStart) {
      resume_clock_sample(&resumeClock, pms, pat, s >= 0 && startedGen == curGen &&
                          ps == PS_PLAYING && st == VID_PLAYING && !seeking);
      if (resumeClock.moving) {
        resumeClock.targetMs = 0;
        resumeClock.coldStart = 0;
        pthread_mutex_lock(&qmu); startupPolls = 0; pthread_mutex_unlock(&qmu);
      }
    }
    if (s >= 0) { int moved = s > posSec + 0.01;
      if (timeFloor >= 0 && s < timeFloor - 2.5) timeFloor = -1;
      if (st == VID_BUFFERING && (s < bufPos || pat <= bufAt + 0.15)) bufPos = s;
      /* Only clear VID_BUFFERING via position movement if the poll was taken
         well after the last <100% buffering callback so an in-flight poll
         from ~50 ms ago never splits a real buffering pause into two halves. */
      int canClearBuf = st == VID_LOADING || (st == VID_BUFFERING && pat > bufAt + 0.45 && s > bufPos + 0.15);
      if (moved && ps == PS_PLAYING && canClearBuf) { st = VID_PLAYING; evBuffering = -1; lastBufPct = -1; }
      if (st == VID_PLAYING && moved && !liveShown) {
        /* Cold opens need real advancing samples for quick reveal. */
        if (!resumeClock.targetMs && !resumeClock.coldStart) { pthread_mutex_lock(&qmu); startupPolls = 0; pthread_mutex_unlock(&qmu); }
#ifdef SB_TPK_NETLOG
        fprintf(stderr, "[native-open] gen=%u at=%u ms stage=first_move cost=0 ms\n",
                (unsigned)curGen, (unsigned)(SDL_GetTicks() - traceOrigin));
#endif
        fprintf(stderr, "[video] ev first picture at %.1f s, %.1f s after load\n", s, now_s() - evLoadAt);
      }
      if (st == VID_PLAYING && moved) liveShown = 1; posSec = s; posAt = pat; } }
  if ((st == VID_BUFFERING) != evBufOn) { evBufOn = st == VID_BUFFERING; fprintf(stderr, "[video] ev buffering %s at %.1f s\n", evBufOn ? "start" : "end", posSec); }
}

/* (from the host's thread, the app sent to the back: the player is paused by the worker at once, whatever the app's loop is doing) */
void video_pause_now(void) {
  pthread_mutex_lock(&qmu);
  if (livePl && livePrepared && P.pause) {
    VidState cur = (VidState)atomic_load(&st);
    if (cur == VID_PLAYING || cur == VID_BUFFERING) {
      q_put_locked(Q_PAUSE, livePl, 0, 0);
      atomic_store(&bgPauseFlag, 1);
    }
  }
  pthread_mutex_unlock(&qmu);
}
void video_set_rate(float r) { if (r < 0.25f || r > 4) r = 1; atomic_store(&rateWant, (int)(r * 100 + 0.5f)); rateAt = now_s(); }
int video_rate_refused(void) { return atomic_exchange(&rateRefused, 0); }
void video_ss_tick(void) {} /* (the TV's screen-saver request is a webOS service; nothing to ask on Samsung) */
