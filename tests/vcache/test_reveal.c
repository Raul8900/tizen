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
  SAMPLE(4200320, 1.66, 1, 0);      /* stale */
  SAMPLE(4201400, 1.70, 1, 0);      /* a second seek */
  SAMPLE(4201380, 1.74, 1, 0);      /* backwards */
  SAMPLE(-1, 1.78, 1, 0);           /* failed service call */
  SAMPLE(4201440, 1.82, 1, 0);
  SAMPLE(4201480, 1.86, 1, 1);
  SAMPLE(INT_MIN, 1.90, 1, 0);
  SAMPLE(INT_MAX, 1.94, 1, 0);
  int budget = 0;
  for (int i = RESUME_POLL_LIMIT; i; i--) budget += resume_poll_ms(i);
  assert(resume_poll_ms(RESUME_POLL_LIMIT) == 40 && resume_poll_ms(1) == 100);
  assert(budget >= 1500 && budget <= 1800 && resume_poll_ms(0) == 250);
  puts("passed retained resume coverage and native clock checks");
  return 0;
}
