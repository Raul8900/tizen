/* Playback progress guards shared by player.c and host unit tests:
   - ResumeGuard (WI-038 / 3a): never overwrite a saved resume position with an
     earlier position after an early Back or failed resume jump until playback
     reaches the target or the viewer explicitly seeks; retry a missed jump once.
   - MarkedGuard (3c): clear P.marked after sustained normal playback well before
     the credits so rewinding out of credits resumes progress saving. */
#ifndef SB_PLAY_GUARD_H
#define SB_PLAY_GUARD_H

#include <limits.h>
#include <math.h>
#include <stddef.h>
#include <string.h>

typedef struct {
  double target;   /* > 0 when a resume jump to this second is expected */
  double armedAt;  /* monotonic seconds when the resume jump was issued */
  int reached;     /* 1 once settled playback reached the target neighborhood */
  int userSought;  /* 1 once the viewer explicitly sought or restarted */
  int retried;     /* 1 once the single corrective retry jump was issued */
} ResumeGuard;

/* Minimum landed position (seconds) considered to have reached target.
   Allows up to 15 s keyframe snap before target while never letting 0 pass. */
static inline double resume_guard_threshold(double target) {
  if (target <= 0) return 0;
  double slack = target * 0.5;
  if (slack > 15.0) slack = 15.0;
  double th = target - slack;
  return th < 2.0 ? (target < 2.0 ? target * 0.5 : 2.0) : th;
}

static inline void resume_guard_arm(ResumeGuard *g, double target) {
  if (!g || !(target > 0)) return;
  if (g->reached || g->userSought) return;
  if (target > g->target) g->target = target;
}

static inline void resume_guard_jumped(ResumeGuard *g, double now) {
  if (!g || g->target <= 0) return;
  if (now > 0) g->armedAt = now;
}

static inline void resume_guard_user_seek(ResumeGuard *g) {
  if (!g) return;
  g->userSought = 1;
}

static inline void resume_guard_observe(ResumeGuard *g, double pos, int live, int settling) {
  if (!g || g->target <= 0 || g->reached || !live || settling) return;
  if (pos >= resume_guard_threshold(g->target)) g->reached = 1;
}

/* Returns 1 if saving `pos` is permitted, 0 if it would clobber an unreached resume place. */
static inline int resume_guard_allow_save(ResumeGuard *g, double pos, int live, int settling) {
  if (!g || g->target <= 0 || g->reached || g->userSought) return 1;
  if (live && !settling && pos >= resume_guard_threshold(g->target)) {
    g->reached = 1;
    return 1;
  }
  return 0;
}

/* Returns 1 once if a resume jump settled well short of target and should be retried. */
static inline int resume_guard_should_retry(ResumeGuard *g, double pos, int live, int settling,
                                            int playing, double now) {
  if (!g || g->target <= 0 || g->reached || g->userSought || g->retried) return 0;
  if (!live || settling || !playing || g->armedAt <= 0) return 0;
  if (now - g->armedAt < 2.5) return 0;
  if (pos >= resume_guard_threshold(g->target)) {
    g->reached = 1;
    return 0;
  }
  g->retried = 1;
  g->armedAt = now;
  return 1;
}

/* Credits boundary matching player.c::at_credits(). */
static inline double credits_start_sec(double dur, int episodic, int hasOutro, double outroStart) {
  if (!(dur > 0)) return 0;
  double tail = episodic ? fmin(120.0, dur * 0.1) : fmin(300.0, dur * 0.06);
  double cs = fmin(dur - tail, dur * 0.95);
  if (hasOutro && outroStart > dur * 0.5 && outroStart < cs) cs = outroStart;
  return cs > 0 ? cs : 0;
}

/* Clear *marked after sustained normal playback (up to 180 s) well before credits.
   Returns 1 on the tick *marked transitions from 1 to 0. */
static inline int marked_guard_tick(int *marked, double *acc, double dt, int playing, int settling,
                                    double pos, double dur, int episodic, int hasOutro, double outroStart) {
  if (!marked || !acc) return 0;
  if (!*marked || !(dur > 0)) { *acc = 0; return 0; }
  double cs = credits_start_sec(dur, episodic, hasOutro, outroStart);
  double margin = fmin(120.0, dur * 0.05);
  int wellBefore = pos >= 0 && pos < cs - margin;
  if (!wellBefore) { *acc = 0; return 0; }
  if (!playing || settling || !(dt > 0) || dt >= 1.0) return 0;
  *acc += dt;
  double need = fmin(180.0, dur * 0.15);
  if (need < 30.0 && dur >= 200.0) need = 30.0;
  if (*acc >= need) {
    *marked = 0;
    *acc = 0;
    return 1;
  }
  return 0;
}

/* Phase 3: shorten Left/Right scrub commit wait from 1.2 s to 0.8 s only when
   the target spot is already cached with >= 3 s of runway (or reaches EOF). */
#define SEEK_WAIT_UNCACHED 1.2
#define SEEK_WAIT_CACHED   0.8
#define SEEK_CACHED_RUNWAY 3.0
#define SEEK_SNAP_MARGIN   2.0

/* Single source of truth for the time window [t0, t1] that must be cached for
   a scrub target. When seek previews are active, snap_at() may snap either
   backward or forward within +/-2.0 s, so cover [target - 2, target + 2 + runway]. */
static inline int seek_window_times(double target, double dur, int snapMargin,
                                    double *t0, double *t1) {
  if (!t0 || !t1 || !isfinite(dur) || !(dur > 0) || !isfinite(target) || target < 0 || target >= dur)
    return 0;
  double pad = snapMargin ? SEEK_SNAP_MARGIN : 0.0;
  *t0 = fmax(0.0, target - pad);
  *t1 = fmin(dur, target + pad + SEEK_CACHED_RUNWAY);
  return 1;
}

/* Pure cue-span resolver shared by mkv_cache_span_try() and unit tests.
   Returns 1 with exact byte span [*b0, *b1) covering [t0, t1),
   0 ONLY when the file is confirmed non-MKV ("notmkv", not MP4) with < 2 cues,
   -1 when dead, loading, failed MKV/MP4 cues, out-of-range, or invalid.
   Note: for MP4 (isMp4 != 0), offsets are video keyframe sample offsets; assumes
   standard interleaved streaming MP4s and rejects inverted/collapsed spans. */
static inline int seek_cue_span(int dead, int isFallback, const char *err, int isMp4,
                                int count, const void *base, size_t stride,
                                size_t tOff, size_t clOff,
                                double t0, double t1, long long size,
                                long long *b0, long long *b1) {
  if (!b0 || !b1 || size <= 0 || !isfinite(t0) || !isfinite(t1) || t0 < 0 || t1 < t0) return -1;
  if (dead) return -1;
  if (count < 2) return (isFallback && !isMp4 && err && !strcmp(err, "notmkv")) ? 0 : -1;
  if (!base || stride < sizeof(double) || stride < sizeof(long long)) return -1;
  const unsigned char *raw = (const unsigned char *)base;
  int lo = 0, hi = count;
  while (lo < hi) {
    int m = (lo + hi) / 2;
    double mt = 0;
    memcpy(&mt, raw + (size_t)m * stride + tOff, sizeof mt);
    if (mt <= t0) lo = m + 1; else hi = m;
  }
  if (!lo) return -1;
  double prevT = 0;
  long long s0 = -1;
  memcpy(&prevT, raw + (size_t)(lo - 1) * stride + tOff, sizeof prevT);
  memcpy(&s0, raw + (size_t)(lo - 1) * stride + clOff, sizeof s0);
  if (!isfinite(prevT) || t0 - prevT > 60.0) return -1;
  int lo2 = lo - 1, hi2 = count;
  while (lo2 < hi2) {
    int m = (lo2 + hi2) / 2;
    double mt = 0;
    memcpy(&mt, raw + (size_t)m * stride + tOff, sizeof mt);
    if (mt < t1) lo2 = m + 1; else hi2 = m;
  }
  long long s1 = size;
  if (lo2 < count) memcpy(&s1, raw + (size_t)lo2 * stride + clOff, sizeof s1);
  if (s0 < 0 || s0 >= size || s1 <= s0 || s1 > size) return -1;
  *b0 = s0;
  *b1 = s1;
  return 1;
}

/* Verify [b0, b1) lies completely inside a single cached span [starts[i], ends[i]).
   Rejects invalid, empty, inverted, or out-of-bounds spans conservatively. */
static inline int seek_bytes_cached(long long b0, long long b1, long long fileSize,
                                    const long long *starts, const long long *ends, int count) {
  if (fileSize <= 0 || count <= 0 || !starts || !ends) return 0;
  if (b0 < 0 || b0 >= fileSize || b1 <= b0 || b1 > fileSize) return 0;
  for (int i = 0; i < count; i++) {
    if (starts[i] <= b0 && ends[i] >= b1) return 1;
  }
  return 0;
}

/* Linear byte-span fallback for confirmed non-MKV files against live VcsWindow ranges.
   Requires full runway [t0, min(dur, t1)] (through fileSize near EOF) with finite bounds. */
static inline int seek_linear_cached(double t0, double t1, double dur, long long fileSize,
                                     const long long *starts, const long long *ends, int count) {
  if (!isfinite(dur) || !(dur > 0) || !isfinite(t0) || !isfinite(t1) || t0 < 0 || t1 < t0 || fileSize <= 0)
    return 0;
  if (t0 >= dur) return 0;
  if (t1 > dur) t1 = dur;
  /* Largest double strictly below 2^63 to prevent float-to-int64 overflow UB. */
  const double maxSafe = 9223372036854774784.0;
  double fsize = (double)fileSize;
  double raw0 = floor(t0 / dur * fsize);
  if (!isfinite(raw0) || raw0 >= fsize || raw0 >= maxSafe) return 0;
  long long b0 = raw0 < 0.0 ? 0 : (long long)raw0;
  long long b1;
  if (t1 >= dur - 1e-3) {
    b1 = fileSize;
  } else {
    double raw1 = ceil(t1 / dur * fsize);
    if (!isfinite(raw1) || raw1 >= fsize || raw1 >= maxSafe) b1 = fileSize;
    else b1 = (long long)raw1;
  }
  if (b0 >= fileSize) return 0;
  if (b1 <= b0) b1 = b0 + 1;
  if (b1 > fileSize) b1 = fileSize;
  return seek_bytes_cached(b0, b1, fileSize, starts, ends, count);
}

/* Unified Phase 3 decision helper (pure C, shared by player.c and tests).
   cueStatus: 1 = exact cue span [cueB0, cueB1) provided;
              0 = confirmed non-MKV linear fallback allowed;
             -1 = busy/unavailable/failed cues -> fail conservative (0 -> 1.2 s). */
static inline int seek_window_cached(int active, int bypass, int conv, int ready, int err,
                                     double target, double dur, int snapMargin,
                                     int cueStatus, long long cueB0, long long cueB1,
                                     long long fileSize, const long long *starts, const long long *ends, int count) {
  if (!active || bypass || conv || !ready || err) return 0;
  double t0 = 0, t1 = 0;
  if (!seek_window_times(target, dur, snapMargin, &t0, &t1)) return 0;
  if (fileSize <= 0 || count <= 0 || !starts || !ends) return 0;
  if (cueStatus > 0) return seek_bytes_cached(cueB0, cueB1, fileSize, starts, ends, count);
  if (cueStatus < 0) return 0;
  return seek_linear_cached(t0, t1, dur, fileSize, starts, ends, count);
}

static inline double seek_commit_wait(int targetCached) {
  return targetCached ? SEEK_WAIT_CACHED : SEEK_WAIT_UNCACHED;
}

#endif
