/* Timing for the Tizen player when a retained file resumes at its bookmark. */
#ifndef SB_RESUME_REVEAL_H
#define SB_RESUME_REVEAL_H

/* One film frame per sample initially. Give slower decoders a little
   longer at a lower rate. Return to normal as soon as movement is seen. */
#define RESUME_POLL_LIMIT 22
static inline int resume_poll_ms(int left) {
  return left > RESUME_POLL_LIMIT - 8 ? 40 : left > 0 ? 100 : 250;
}

/* Position samples from the player service, never the extrapolated UI clock.
   A seek callback or a single jump to the bookmark doesn't prove movement.
   When coldStart is set (targetMs <= 0), two positive advancing samples near
   the start of the file prove movement for a fresh 0:00 open. */
typedef struct {
  int targetMs, previousMs, moving, coldStart;
  double previousAt;
} ResumeClock;

static inline void resume_clock_sample(ResumeClock *clock, int ms, double at, int playing) {
  if (clock->targetMs <= 0 && !clock->coldStart) return;
  long long delta = (long long)ms - clock->previousMs;
  double dt = at - clock->previousAt;
  /* Allow up to 10 s backward or forward keyframe GOP snap on 4K remuxes while
     rejecting 0:00 or wrong-scene landings (resume_can_reveal() still enforces
     drift < 4 s independently via resume_covered()). Accept up to 0.55 s poll
     gaps so normal 250 ms polling or a single player-service IPC spike cannot
     disable the quick reveal while genuinely stale samples still fall back safely. */
  int near;
  if (clock->targetMs > 0) {
    near = playing && ms > 0 &&
           (long long)ms - clock->targetMs > -10000 && (long long)ms - clock->targetMs < 11000;
  } else {
    near = playing && ms > 0 && ms < 15000;
  }
  clock->moving = near && clock->previousMs > 0 && dt > 0 && dt < 0.55 &&
                  delta > 10 && delta <= 2000 * dt + 100;
  clock->previousMs = near ? ms : 0;
  clock->previousAt = at;
}

/* A restored index may contain only the file header. Check the saved
   position again once duration (and therefore Trakt progress) is known.
   Require at least a second of estimated media beyond the resume point. */
static inline int resume_covered(double target, double duration, long long size,
                                 long long bookmarkMs, long long bytes) {
  if (target <= 0 || duration <= target || size <= 0 || bookmarkMs <= 0 || bytes <= 0) return 0;
  double drift = target - bookmarkMs / 1000.0;
  return drift > -1 && drift < 4 && bytes >= (size / duration) * (1 + (drift > 0 ? drift : 0));
}

#endif
