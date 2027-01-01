/* The fast reveal needs both retained bytes and real native playback. */
#include "core/resume_reveal.h"
#include <assert.h>
#include <limits.h>
#include <stdio.h>

int main(void) {
  const long long size = 90000000000LL, second = 10000000, bookmark = 4200000;
  assert(resume_covered(4200, 9000, size, bookmark, second));
  assert(!resume_covered(4200, 9000, size, bookmark, second - 1));
  assert(!resume_covered(4201, 9000, size, bookmark, second));
  assert(resume_covered(4201, 9000, size, bookmark, 2 * second));
  assert(resume_covered(4199.75, 9000, size, bookmark, second));
  assert(!resume_covered(4199, 9000, size, bookmark, size));
  assert(!resume_covered(4204, 9000, size, bookmark, size));
  assert(!resume_covered(4200, 0, size, bookmark, size));
  assert(!resume_covered(4200, 4200, size, bookmark, size));
  assert(!resume_covered(4200, 9000, size, 0, size));
  assert(!resume_covered(4200, 9000, 0, bookmark, size));
  assert(!resume_covered(4200, 9000, size, bookmark, 0));
  assert(!resume_covered(0, 9000, size, 1, size));

  ResumeClock c = {0};
  resume_clock_sample(&c, 4200000, 1., 1);
  assert(!c.moving && !c.previousMs);
  c.targetMs = 4200000;
#define SAMPLE(ms, t, playing, expected) do { \
  resume_clock_sample(&c, ms, t, playing); \
  assert(c.moving == (expected)); \
} while (0)
  SAMPLE(100, 1.04, 1, 0);          /* advance in a different scene */
  SAMPLE(140, 1.08, 1, 0);
  SAMPLE(4200000, 1.12, 1, 0);      /* seek callback and a stationary clock */
  SAMPLE(4200000, 1.16, 1, 0);
  SAMPLE(4200005, 1.20, 1, 0);
  SAMPLE(4200042, 1.24, 1, 1);
  SAMPLE(4200084, 1.28, 0, 0);      /* buffering, stalled or paused */
  SAMPLE(4200126, 1.32, 1, 0);
  SAMPLE(4200168, 1.36, 1, 1);
  SAMPLE(4200208, 1.36, 1, 0);      /* duplicate poll time */
  SAMPLE(4200468, 1.62, 1, 1);      /* 260 ms post-budget poll still confirms motion */
  SAMPLE(4200918, 2.07, 1, 1);      /* 450 ms IPC spike still confirms motion */
  SAMPLE(4201020, 2.67, 1, 0);      /* 600 ms stale gap rejected */
  SAMPLE(4202200, 2.87, 1, 0);      /* discontinuous jump (> 2000*dt + 100) rejected */
  SAMPLE(4202180, 2.91, 1, 0);      /* backwards */
  SAMPLE(-1, 2.95, 1, 0);           /* failed service call */
  SAMPLE(4202240, 2.99, 1, 0);
  SAMPLE(4202280, 3.03, 1, 1);
  /* 4K remux 8 s backward or 4.5 s forward GOP landing is accepted;
     >10 s behind or >=11 s ahead rejected. */
  SAMPLE(4192000, 3.07, 1, 0);
  SAMPLE(4192042, 3.11, 1, 1);
  SAMPLE(4189000, 3.15, 1, 0);
  SAMPLE(4189042, 3.19, 1, 0);
  SAMPLE(4204500, 3.23, 1, 0);
  SAMPLE(4204542, 3.27, 1, 1);
  SAMPLE(4211500, 3.31, 1, 0);
  SAMPLE(4211542, 3.35, 1, 0);
  SAMPLE(INT_MIN, 3.39, 1, 0);
  SAMPLE(INT_MAX, 3.43, 1, 0);
  int budget = 0;
  for (int i = RESUME_POLL_LIMIT; i; i--) budget += resume_poll_ms(i);
  assert(resume_poll_ms(RESUME_POLL_LIMIT) == 40 && resume_poll_ms(1) == 100);
  assert(budget >= 1500 && budget <= 1800 && resume_poll_ms(0) == 250);

  /* Cold 0:00 open: requires coldStart=1 and two positive advancing samples < 15 s. */
  ResumeClock z = {0};
  resume_clock_sample(&z, 42, 1.00, 1);
  assert(!z.moving && !z.previousMs);
  z.coldStart = 1;
  resume_clock_sample(&z, 0, 1.00, 1);        /* 0 ms alone never counts */
  assert(!z.moving && !z.previousMs);
  resume_clock_sample(&z, 42, 1.04, 1);       /* first positive sample */
  assert(!z.moving && z.previousMs == 42);
  resume_clock_sample(&z, 42, 1.08, 1);       /* stuck clock rejected */
  assert(!z.moving);
  resume_clock_sample(&z, 84, 1.12, 1);       /* real advance proves movement */
  assert(z.moving);
  resume_clock_sample(&z, 126, 1.16, 0);      /* buffering/paused resets */
  assert(!z.moving && !z.previousMs);
  resume_clock_sample(&z, 168, 1.20, 1);
  assert(!z.moving);
  resume_clock_sample(&z, 210, 1.24, 1);
  assert(z.moving);
  resume_clock_sample(&z, 15000, 1.28, 1);    /* out of 0:00 cold window rejected */
  assert(!z.moving && !z.previousMs);
  resume_clock_sample(&z, 15042, 1.32, 1);
  assert(!z.moving);
  puts("passed retained resume coverage and native clock checks");
  return 0;
}
