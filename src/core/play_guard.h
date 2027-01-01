/* Playback progress guards shared by player.c and host unit tests:
   - ResumeGuard (WI-038 / 3a): never overwrite a saved resume position with an
     earlier position after an early Back or failed resume jump until playback
     reaches the target or the viewer explicitly seeks; retry a missed jump once.
   - MarkedGuard (3c): clear P.marked after sustained normal playback well before
     the credits so rewinding out of credits resumes progress saving. */
#ifndef SB_PLAY_GUARD_H
#define SB_PLAY_GUARD_H

#include <math.h>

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

#endif
