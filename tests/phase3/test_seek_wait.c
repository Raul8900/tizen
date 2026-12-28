/* Phase 3 unit tests: 0.8 s cached seek commit wait vs 1.2 s uncached wait. */
#include "core/play_guard.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

static void test_byte_ranges(void) {
  const long long fileSize = 50LL * 1024 * 1024 * 1024; /* 50 GiB */
  const long long starts[2] = { 0, 1000LL << 20 };
  const long long ends[2]   = { 24LL << 20, 1200LL << 20 };

  /* Inside second cached range with plenty of runway */
  assert(seek_bytes_cached(1050LL << 20, 1080LL << 20, fileSize, starts, ends, 2) == 1);
  assert(fabs(seek_commit_wait(1) - 0.8) < 1e-9);

  /* Exact boundaries (start inclusive, end exclusive) */
  assert(seek_bytes_cached(1000LL << 20, 1200LL << 20, fileSize, starts, ends, 2) == 1);
  assert(seek_bytes_cached((1000LL << 20) - 1, 1050LL << 20, fileSize, starts, ends, 2) == 0);
  assert(seek_bytes_cached(1050LL << 20, (1200LL << 20) + 1, fileSize, starts, ends, 2) == 0);

  /* At exact tail edge (needs runway past 1200 MiB) -> NOT cached (keeps 1.2 s) */
  assert(seek_bytes_cached(1190LL << 20, 1220LL << 20, fileSize, starts, ends, 2) == 0);
  assert(fabs(seek_commit_wait(0) - 1.2) < 1e-9);

  /* Inside uncached gap between ranges */
  assert(seek_bytes_cached(500LL << 20, 530LL << 20, fileSize, starts, ends, 2) == 0);

  /* Two adjacent unmerged ranges: single-span check stays conservative */
  const long long adjS[2] = { 100, 200 }, adjE[2] = { 200, 300 };
  assert(seek_bytes_cached(150, 250, 1000, adjS, adjE, 2) == 0);
  assert(seek_bytes_cached(100, 200, 1000, adjS, adjE, 2) == 1);

  /* Full-file and last-byte spans */
  const long long fullS[1] = { 0 }, fullE[1] = { fileSize };
  assert(seek_bytes_cached(0, fileSize, fileSize, fullS, fullE, 1) == 1);
  assert(seek_bytes_cached(fileSize - 1, fileSize, fileSize, fullS, fullE, 1) == 1);

  /* Inverted / empty / out-of-bounds / invalid inputs rejected */
  assert(seek_bytes_cached(500, 500, fileSize, fullS, fullE, 1) == 0);
  assert(seek_bytes_cached(600, 500, fileSize, fullS, fullE, 1) == 0);
  assert(seek_bytes_cached(fileSize - 1, fileSize + 1, fileSize, fullS, fullE, 1) == 0);
  assert(seek_bytes_cached(-1, 10, fileSize, starts, ends, 2) == 0);
  assert(seek_bytes_cached(fileSize, fileSize, fileSize, starts, ends, 2) == 0);
  assert(seek_bytes_cached(0, 10, 0, starts, ends, 2) == 0);
  assert(seek_bytes_cached(0, 10, fileSize, starts, ends, 0) == 0);
  assert(seek_bytes_cached(0, 10, fileSize, NULL, ends, 2) == 0);
  printf("PASS test_byte_ranges\n");
}

static void test_linear_and_window_decisions(void) {
  const double dur = 7200.0; /* 2 hours */
  const long long fileSize = 7200000000LL; /* 1 MB/s linear for exact math */
  /* Cached: [0, 72 MB) = 0..72 s, [3600 MB, 3744 MB) = 3600..3744 s */
  const long long starts[2] = { 0, 3600000000LL };
  const long long ends[2]   = { 72000000LL, 3744000000LL };

  /* Non-MKV linear path: inside range with >= 3 s ahead -> cached (0.8 s) */
  assert(seek_window_cached(1, 0, 0, 1, 0, 3650.0, dur, 0, 0, 0, 0, fileSize, starts, ends, 2) == 1);
  /* Exact 3.0 s runway passes; 2.9 s runway fails */
  assert(seek_window_cached(1, 0, 0, 1, 0, 3741.0, dur, 0, 0, 0, 0, fileSize, starts, ends, 2) == 1);
  assert(seek_window_cached(1, 0, 0, 1, 0, 3741.1, dur, 0, 0, 0, 0, fileSize, starts, ends, 2) == 0);

  /* Preview +/-2.0 s snap margin:
     - Backward snap: 3601 s needs 3599 s (uncached) -> 0; 3602 s needs 3600 s -> 1.
     - Forward snap: 3740 s with runway 3 s + forward 2 s needs 3745 s (uncached past 3744) -> 0;
       3739 s needs 3744 s (exact edge) -> 1; without snapMargin 3740 s only needs 3743 s -> 1. */
  assert(seek_window_cached(1, 0, 0, 1, 0, 3601.0, dur, 0, 0, 0, 0, fileSize, starts, ends, 2) == 1);
  assert(seek_window_cached(1, 0, 0, 1, 0, 3601.0, dur, 1, 0, 0, 0, fileSize, starts, ends, 2) == 0);
  assert(seek_window_cached(1, 0, 0, 1, 0, 3602.0, dur, 1, 0, 0, 0, fileSize, starts, ends, 2) == 1);
  assert(seek_window_cached(1, 0, 0, 1, 0, 3740.0, dur, 0, 0, 0, 0, fileSize, starts, ends, 2) == 1);
  assert(seek_window_cached(1, 0, 0, 1, 0, 3740.0, dur, 1, 0, 0, 0, fileSize, starts, ends, 2) == 0);
  assert(seek_window_cached(1, 0, 0, 1, 0, 3739.0, dur, 1, 0, 0, 0, fileSize, starts, ends, 2) == 1);

  /* Huge fileSize near LLONG_MAX: must never overflow double->long long */
  const long long hugeS[1] = { 0 }, hugeE[1] = { LLONG_MAX };
  assert(seek_linear_cached(100.0, 103.0, 200.0, LLONG_MAX, hugeS, hugeE, 1) == 1);
  assert(seek_linear_cached(199.9, 199.9995, 200.0, LLONG_MAX, hugeS, hugeE, 1) == 1);

  /* MKV exact cue span path (cueStatus == 1): intra-GOP covering 1000..1040 MB when only 1000..1012 MB is cached -> 0! */
  const long long gopS[1] = { 1000LL << 20 }, gopE[1] = { 1012LL << 20 };
  assert(seek_window_cached(1, 0, 0, 1, 0, 106.0, dur, 0, 1, 1000LL << 20, 1040LL << 20,
                            fileSize, gopS, gopE, 1) == 0);
  const long long gopFullE[1] = { 1040LL << 20 };
  assert(seek_window_cached(1, 0, 0, 1, 0, 106.0, dur, 0, 1, 1000LL << 20, 1040LL << 20,
                            fileSize, gopS, gopFullE, 1) == 1);

  /* Busy trylock / unloaded MKV cues (cueStatus == -1) -> always conservative 0 (1.2 s) */
  assert(seek_window_cached(1, 0, 0, 1, 0, 3650.0, dur, 0, -1, 0, 0, fileSize, starts, ends, 2) == 0);

  /* Off / bypass / DTS conv / not ready / error -> always 0 (1.2 s) */
  assert(seek_window_cached(0, 0, 0, 1, 0, 3650.0, dur, 0, 0, 0, 0, fileSize, starts, ends, 2) == 0);
  assert(seek_window_cached(1, 1, 0, 1, 0, 3650.0, dur, 0, 0, 0, 0, fileSize, starts, ends, 2) == 0);
  assert(seek_window_cached(1, 0, 2, 1, 0, 3650.0, dur, 0, 0, 0, 0, fileSize, starts, ends, 2) == 0);
  assert(seek_window_cached(1, 0, 0, 0, 0, 3650.0, dur, 0, 0, 0, 0, fileSize, starts, ends, 2) == 0);
  assert(seek_window_cached(1, 0, 0, 1, 1, 3650.0, dur, 0, 0, 0, 0, fileSize, starts, ends, 2) == 0);

  /* Near EOF: must cover all the way to EOF (missing last second -> 0!) */
  const long long eofMissingS[1] = { fileSize - 20000000LL }, eofMissingE[1] = { fileSize - 1000000LL };
  assert(seek_window_cached(1, 0, 0, 1, 0, 7198.5, dur, 0, 0, 0, 0, fileSize, eofMissingS, eofMissingE, 1) == 0);
  const long long eofFullE[1] = { fileSize };
  assert(seek_window_cached(1, 0, 0, 1, 0, 7198.5, dur, 0, 0, 0, 0, fileSize, eofMissingS, eofFullE, 1) == 1);

  /* Short file (dur < 3.0 s) fully cached */
  const long long shortS[1] = { 0 }, shortE[1] = { 2000000LL };
  assert(seek_window_cached(1, 0, 0, 1, 0, 0.5, 2.0, 0, 0, 0, 0, 2000000LL, shortS, shortE, 1) == 1);

  /* NaN / +Inf / -Inf / target >= dur -> NEVER UB, always 0 */
  double nanV = NAN, infV = INFINITY;
  assert(seek_window_cached(1, 0, 0, 1, 0, nanV, dur, 0, 0, 0, 0, fileSize, starts, ends, 2) == 0);
  assert(seek_window_cached(1, 0, 0, 1, 0, infV, dur, 0, 0, 0, 0, fileSize, starts, ends, 2) == 0);
  assert(seek_window_cached(1, 0, 0, 1, 0, -infV, dur, 0, 0, 0, 0, fileSize, starts, ends, 2) == 0);
  assert(seek_window_cached(1, 0, 0, 1, 0, 10.0, nanV, 0, 0, 0, 0, fileSize, starts, ends, 2) == 0);
  assert(seek_window_cached(1, 0, 0, 1, 0, 10.0, infV, 0, 0, 0, 0, fileSize, starts, ends, 2) == 0);
  assert(seek_window_cached(1, 0, 0, 1, 0, dur, dur, 0, 0, 0, 0, fileSize, starts, ends, 2) == 0);
  assert(seek_window_cached(1, 0, 0, 1, 0, dur + 5.0, dur, 0, 0, 0, 0, fileSize, starts, ends, 2) == 0);
  printf("PASS test_linear_and_window_decisions\n");
}

typedef struct { double t; double d; long long cl; int pad; } FakePoint;

static void test_cue_span_resolution(void) {
  const long long sz = 1000LL << 20;
  const FakePoint pts[4] = {
    {  10.0, 0, 100LL << 20, 0 },
    {  20.0, 0, 200LL << 20, 0 },
    {  30.0, 0, 400LL << 20, 0 },
    {  40.0, 0, 500LL << 20, 0 },
  };
  long long b0 = -1, b1 = -1;

  /* Intra-GOP target: [16, 19] lies between cues 10 s and 20 s -> must span [100 MiB, 200 MiB) */
  assert(seek_cue_span(0, 0, "", 0, 4, pts, sizeof(FakePoint),
                       offsetof(FakePoint, t), offsetof(FakePoint, cl),
                       16.0, 19.0, sz, &b0, &b1) == 1);
  assert(b0 == (100LL << 20) && b1 == (200LL << 20));

  /* Cross-GOP target: [18, 23] spans cue 10 s through cue 30 s -> [100 MiB, 400 MiB) */
  assert(seek_cue_span(0, 0, "", 0, 4, pts, sizeof(FakePoint),
                       offsetof(FakePoint, t), offsetof(FakePoint, cl),
                       18.0, 23.0, sz, &b0, &b1) == 1);
  assert(b0 == (100LL << 20) && b1 == (400LL << 20));

  /* Past last cue (lo2 == count) -> must extend to file size (EOF) */
  assert(seek_cue_span(0, 0, "", 0, 4, pts, sizeof(FakePoint),
                       offsetof(FakePoint, t), offsetof(FakePoint, cl),
                       42.0, 45.0, sz, &b0, &b1) == 1);
  assert(b0 == (500LL << 20) && b1 == sz);

  /* Before first cue (!lo) -> -1 */
  assert(seek_cue_span(0, 0, "", 0, 4, pts, sizeof(FakePoint),
                       offsetof(FakePoint, t), offsetof(FakePoint, cl),
                       5.0, 8.0, sz, &b0, &b1) == -1);

  /* Gap > 60 s after last cue -> -1 */
  assert(seek_cue_span(0, 0, "", 0, 4, pts, sizeof(FakePoint),
                       offsetof(FakePoint, t), offsetof(FakePoint, cl),
                       105.0, 108.0, sz, &b0, &b1) == -1);

  /* Dead session -> -1 even with valid cues */
  assert(seek_cue_span(1, 0, "", 0, 4, pts, sizeof(FakePoint),
                       offsetof(FakePoint, t), offsetof(FakePoint, cl),
                       16.0, 19.0, sz, &b0, &b1) == -1);

  /* count < 2: ONLY confirmed non-MKV ("notmkv", !mp4) returns 0; failed MKV cues return -1 */
  assert(seek_cue_span(0, 1, "notmkv", 0, 0, NULL, sizeof(FakePoint),
                       offsetof(FakePoint, t), offsetof(FakePoint, cl),
                       16.0, 19.0, sz, &b0, &b1) == 0);
  assert(seek_cue_span(0, 1, "notmkv", 1, 0, NULL, sizeof(FakePoint),
                       offsetof(FakePoint, t), offsetof(FakePoint, cl),
                       16.0, 19.0, sz, &b0, &b1) == -1);
  assert(seek_cue_span(0, 1, "net", 0, 0, NULL, sizeof(FakePoint),
                       offsetof(FakePoint, t), offsetof(FakePoint, cl),
                       16.0, 19.0, sz, &b0, &b1) == -1);
  assert(seek_cue_span(0, 1, "notracks", 0, 0, NULL, sizeof(FakePoint),
                       offsetof(FakePoint, t), offsetof(FakePoint, cl),
                       16.0, 19.0, sz, &b0, &b1) == -1);
  assert(seek_cue_span(0, 1, "notext", 0, 0, NULL, sizeof(FakePoint),
                       offsetof(FakePoint, t), offsetof(FakePoint, cl),
                       16.0, 19.0, sz, &b0, &b1) == -1);
  assert(seek_cue_span(0, 0, "", 0, 0, NULL, sizeof(FakePoint),
                       offsetof(FakePoint, t), offsetof(FakePoint, cl),
                       16.0, 19.0, sz, &b0, &b1) == -1);

  /* Inverted / equal offsets (s1 <= s0) -> -1 */
  const FakePoint badPts[2] = { { 10.0, 0, 300LL << 20, 0 }, { 20.0, 0, 200LL << 20, 0 } };
  assert(seek_cue_span(0, 0, "", 0, 2, badPts, sizeof(FakePoint),
                       offsetof(FakePoint, t), offsetof(FakePoint, cl),
                       12.0, 15.0, sz, &b0, &b1) == -1);
  const FakePoint eqPts[2] = { { 10.0, 0, 200LL << 20, 0 }, { 20.0, 0, 200LL << 20, 0 } };
  assert(seek_cue_span(0, 0, "", 0, 2, eqPts, sizeof(FakePoint),
                       offsetof(FakePoint, t), offsetof(FakePoint, cl),
                       12.0, 15.0, sz, &b0, &b1) == -1);

  /* NaN / Inf / inverted times -> -1 */
  assert(seek_cue_span(0, 0, "", 0, 4, pts, sizeof(FakePoint),
                       offsetof(FakePoint, t), offsetof(FakePoint, cl),
                       NAN, 19.0, sz, &b0, &b1) == -1);
  assert(seek_cue_span(0, 0, "", 0, 4, pts, sizeof(FakePoint),
                       offsetof(FakePoint, t), offsetof(FakePoint, cl),
                       20.0, 19.0, sz, &b0, &b1) == -1);
  printf("PASS test_cue_span_resolution\n");
}

int main(void) {
  test_byte_ranges();
  test_linear_and_window_decisions();
  test_cue_span_resolution();
  printf("ALL PHASE 3 TESTS PASSED\n");
  return 0;
}
