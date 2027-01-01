/* Exercise the real Tizen command queue and pump. Only the service and host
   are fakes. Hold the playback clock past the initial burst of fast polls. */
#include <assert.h>
#include <stdatomic.h>
#include <unistd.h>
#define SB_TPK 1
static int sbh_newer(void) { return 1; }
static int sbh_clip_open(void) { return 0; }
static void *sbh_native_window(void) { return (void *)1; }
static void sbh_trace(const char *tag, const char *msg) {}
void sbh_drawable(int *w, int *h) { *w = 1920; *h = 1080; }
#include "platform/tizen/video_tizen.c"

static atomic_int resolveAllow, resolveEntered, resolveHold, resolveDone;
int net_pipe_sync(const char *url, const char *hdr, int head, NetHdrSink hs, NetSink sink, void *ud, int stall) {
  (void)url; (void)hdr; (void)head; (void)stall;
  assert(atomic_load(&resolveAllow));
  atomic_fetch_add(&resolveEntered, 1);
  while (atomic_load(&resolveHold)) usleep(2000);
  if (hs) hs("Location: https://cdn.example/final.mkv\r\n", ud);
  if (sink) { unsigned char b = 0; sink(&b, 1, ud); }
  atomic_fetch_add(&resolveDone, 1);
  return 206;
}
int hproxy_url(const char *url, const char *hdr, const char *resp, char *out, size_t cap) {
  assert(0); return 0;
}
static atomic_int reads, advance;
static atomic_int manual, serviceMs, seekCount, blockRead, failNextSeek, deferStartOnSeek, startCalls;
static cb0 done[8];
static void *token[8];
static int target, elapsed;
static int create(void **h) { *h = (void *)1; return 0; }
static int set_uri(void *h, const char *url) { return 0; }
static int prepare(void *h, cb0 cb, void *data) { cb(data); return 0; }
static int seek(void *h, int ms, bool accurate, cb0 cb, void *data) {
  if (atomic_exchange(&failNextSeek, 0)) return -1;
  if (atomic_load(&manual)) {
    int i = atomic_load(&seekCount);
    assert(i < 8);
    done[i] = cb; token[i] = data;
    atomic_store(&seekCount, i + 1);
    return 0;
  }
  target = ms; cb(data); return 0;
}
static int start(void *h) {
  atomic_fetch_add(&startCalls, 1);
  if (atomic_exchange(&deferStartOnSeek, 0)) return (int)0xfe6c0022;
  if (!atomic_load(&manual)) assert(target == 53000);
  return 0;
}
static int duration(void *h, int *ms) { *ms = 90000; return 0; }
static int state(void *h, int *value) { *value = atomic_load(&startCalls) == 1 && atomic_load(&manual) && atomic_load(&seekCount) > 0 && __atomic_load_n(&seekPending, __ATOMIC_ACQUIRE) ? PS_READY : PS_PLAYING; return 0; }
static int position(void *h, int *ms) {
  if (atomic_load(&manual)) {
    *ms = atomic_load(&serviceMs);
    if (atomic_load(&blockRead)) {
      atomic_store(&blockRead, 2);
      while (atomic_load(&blockRead)) usleep(1000);
    }
    return *ms < 0 ? -1 : 0;
  }
  if (atomic_load(&advance)) elapsed += 40;
  *ms = target + elapsed;
  /* A failed read must never turn an output value into a real sample. */
  if (atomic_fetch_add(&reads, 1) == 3) { *ms += 40; return -1; }
  return 0;
}
static double bookmark(void) { return 53; }
static double cold(void) { return 0; }
static void wait_sample(int expected) {
  double start = lastPollAt, deadline = now_s() + 3;
  for (;;) {
    video_pump();
    pthread_mutex_lock(&pmu);
    int seen = lastPollAt > start && lastPollAt == pub.at && pub.posMs == expected;
    pthread_mutex_unlock(&pmu);
    if (seen) return;
    assert(now_s() < deadline);
    usleep(3000);
  }
}
static void wait_counter(atomic_int *counter, int value) {
  double deadline = now_s() + 3;
  while (atomic_load(counter) != value) {
    assert(now_s() < deadline);
    usleep(3000);
  }
}
static void cold_and_seeks(void) {
  atomic_store(&manual, 1);
  video_load_resume("http://127.0.0.1:1/cold", cold);
  wait_sample(0);
  pthread_mutex_lock(&qmu); assert(startupPolls > 0); pthread_mutex_unlock(&qmu);
  assert(!video_live() && !video_resume_moving());
  atomic_store(&serviceMs, 40);
  wait_sample(40);
  assert(video_live() && !video_resume_moving());
  atomic_store(&serviceMs, 80);
  wait_sample(80);
  assert(video_live() && video_resume_moving());
  pthread_mutex_lock(&qmu); assert(startupPolls == 0); pthread_mutex_unlock(&qmu);

  /* A position poll started before a short jump lands after it. Even
     though the old time is within four seconds, it belongs to the old seek. */
  atomic_store(&blockRead, 1);
  wait_counter(&blockRead, 2);
  video_seek(2);
  atomic_store(&blockRead, 0);
  wait_counter(&seekCount, 1);
  video_pump();
  assert(video_settling() && video_time() == 2);

  /* A late callback for the first jump and a failed read near zero
     must both leave the second jump pending. */
  atomic_store(&serviceMs, -1);
  video_seek(0);
  wait_counter(&seekCount, 2);
  done[0](token[0]);
  wait_sample(-1);
  assert(video_settling() && video_time() == 0);
  done[1](token[1]);
  video_pump();
  assert(!video_settling()); /* callback works without position support */
  atomic_store(&serviceMs, 41000);
  wait_sample(41000);
  assert(video_time() < 1);
  atomic_store(&serviceMs, 80);
  wait_sample(80);
  assert(video_time() >= .08 && video_time() < 1);

  /* A valid landing needs no callback. A far keyframe after a callback
     eventually takes precedence over the requested position. */
  video_seek(42);
  wait_counter(&seekCount, 3);
  atomic_store(&serviceMs, 41800);
  wait_sample(41800);
  assert(!video_settling() && video_time() >= 41.8 && video_time() < 42.8);
  video_seek(67);
  wait_counter(&seekCount, 4);
  done[3](token[3]);
  video_pump();
  atomic_store(&serviceMs, 61000);
  wait_sample(61000);
  assert(video_time() >= 67);
  double deadline = now_s() + 2;
  while (video_time() >= 67) {
    video_pump(); assert(now_s() < deadline); usleep(3000);
  }
  assert(video_time() >= 61 && video_time() < 62);
  video_unload();
  atomic_store(&serviceMs, 0);
  video_load("http://127.0.0.1:1/direct");
  wait_sample(0);
  /* WI-001 gives ordinary cold loads up to six 50 ms polls until first motion. */
  pthread_mutex_lock(&qmu); assert(startupPolls > 0); pthread_mutex_unlock(&qmu);
  atomic_store(&serviceMs, 40);
  wait_sample(40);
  assert(video_live() && !video_resume_moving());
  atomic_store(&serviceMs, 80);
  wait_sample(80);
  assert(video_live() && video_resume_moving());
  pthread_mutex_lock(&qmu); assert(startupPolls == 0); pthread_mutex_unlock(&qmu);
  atomic_store(&serviceMs, 0);
  /* Fill the waiting queue while the worker is blocked in the fake
     service. A dropped jump must keep accepting the actual clock. */
  atomic_store(&blockRead, 1);
  wait_counter(&blockRead, 2);
  pthread_mutex_lock(&qmu); assert(!qn); memset(q, 0, sizeof q); qn = 64; pthread_mutex_unlock(&qmu);
  video_seek(17);
  pthread_mutex_lock(&qmu); qn = 0; pthread_mutex_unlock(&qmu);
  atomic_store(&blockRead, 0);
  wait_sample(0);
  assert(!video_settling() && video_time() < 1);
  video_unload();
  puts("passed cold-open polling, stale reads, late seek callbacks, zero and keyframe landings");
}
static void playback_fixes(void) {
  /* Stale poll after on_buffering(0) must NOT prematurely exit VID_BUFFERING,
     and video_time() must stay monotone across playing <-> buffering and late polls. */
  atomic_store(&manual, 1);
  atomic_store(&serviceMs, 10000);
  video_load("http://127.0.0.1:1/vcp/mono");
  wait_sample(10000);
  atomic_store(&serviceMs, 10100);
  wait_sample(10100);
  atomic_store(&serviceMs, 10200);
  wait_sample(10200);
  assert(video_state() == VID_PLAYING && video_live());
  double tBefore = video_time();
  assert(tBefore >= 10.2);

  /* Simulate late poll (> 1.0 s since posAt): video_time() clamps at +0.5 s, never snaps backward. */
  posAt = now_s() - 0.40;
  double t400 = video_time();
  assert(t400 >= tBefore && t400 <= posSec + 0.51);
  posAt = now_s() - 1.25;
  double t1250 = video_time();
  assert(t1250 >= t400 && t1250 <= posSec + 0.51);

  /* Enter VID_BUFFERING via on_buffering(0): video_time() must not drop backward. */
  on_buffering(0, (void *)(uintptr_t)curGen);
  video_pump();
  assert(video_state() == VID_BUFFERING);
  double tBuf = video_time();
  assert(tBuf >= t1250 - 0.001);

  /* An immediate in-flight poll with +100 ms must NOT split buffering into VID_PLAYING. */
  atomic_store(&serviceMs, 10300);
  wait_sample(10300);
  assert(video_state() == VID_BUFFERING);
  assert(video_time() >= tBuf - 0.001);

  /* on_buffering(100) exits VID_BUFFERING immediately and keeps time monotone. */
  on_buffering(100, (void *)(uintptr_t)curGen);
  video_pump();
  assert(video_state() == VID_PLAYING);
  assert(video_time() >= tBuf - 0.001);

  /* If 100% never arrives, sustained real motion (> 0.45 s after bufAt, > 0.15 s past bufPos) recovers. */
  on_buffering(0, (void *)(uintptr_t)curGen);
  video_pump();
  assert(video_state() == VID_BUFFERING);
  bufAt = now_s() - 0.60;
  atomic_store(&serviceMs, 10600);
  wait_sample(10600);
  assert(video_state() == VID_PLAYING && video_time() >= 10.6);

  /* Explicit backward seek still resets the floor immediately. */
  video_seek(3.0);
  assert(video_time() <= 3.05);
  video_unload();
  while (!q_idle()) usleep(3000);
  puts("passed buffering anti-split and monotone video_time");
}
static void resolving_state(void) {
  assert(!video_resolving());
  atomic_store(&manual, 1);
  atomic_store(&serviceMs, 0);
  atomic_store(&resolveAllow, 1);
  atomic_store(&resolveEntered, 0);
  atomic_store(&resolveDone, 0);
  atomic_store(&resolveHold, 1);

  /* Cancel while redirect resolver thread is still in flight. */
  video_load("https://addon.example/slow-resolve");
  wait_counter(&resolveEntered, 1);
  assert(video_resolving() && !video_has_media());
  video_unload();
  assert(!video_resolving() && !video_has_media());
  atomic_store(&resolveHold, 0);
  wait_counter(&resolveDone, 1);
  video_pump();
  /* Stale completion must NOT flip video_resolving() or start the player. */
  assert(!video_resolving() && !video_has_media() && video_state() == VID_IDLE);

  /* Normal redirect resolves, clears video_resolving(), and hands off to AVPlay. */
  atomic_store(&resolveHold, 1);
  video_load("https://addon.example/ok-resolve");
  wait_counter(&resolveEntered, 2);
  assert(video_resolving() && !video_has_media());
  atomic_store(&resolveHold, 0);
  double deadline = now_s() + 3;
  while (video_resolving()) { assert(now_s() < deadline); usleep(2000); }
  while (!video_has_media()) { video_pump(); assert(now_s() < deadline); usleep(2000); }
  assert(!video_resolving() && video_has_media());
  video_unload();
  while (!q_idle()) usleep(3000);
  atomic_store(&resolveAllow, 0);
  assert(!video_resolving());
  puts("passed redirect resolver state and cancel race");
}
static void prestart_seek_recovery(void) {
  /* 1. Pre-start seek refused synchronously (returns -1): must NOT wedge seeking for 10 s. */
  atomic_store(&manual, 1);
  atomic_store(&seekCount, 0);
  atomic_store(&startCalls, 0);
  atomic_store(&serviceMs, 0);
  atomic_store(&failNextSeek, 1);
  video_load_resume("http://127.0.0.1:1/refused-seek", bookmark);
  double deadline = now_s() + 3;
  while (video_state() != VID_PLAYING) { video_pump(); assert(now_s() < deadline); usleep(2000); }
  assert(!video_settling());
  video_unload();
  while (!q_idle()) usleep(3000);

  /* 2. Pre-start start() returns INVALID_STATE while set_play_position is still running:
        must wait for on_seek and retry start() cleanly instead of failing with VID_ERROR. */
  atomic_store(&seekCount, 0);
  atomic_store(&startCalls, 0);
  atomic_store(&serviceMs, 53000);
  atomic_store(&deferStartOnSeek, 1);
  video_load_resume("http://127.0.0.1:1/deferred-start", bookmark);
  deadline = now_s() + 3;
  while (atomic_load(&seekCount) < 1 || atomic_load(&startCalls) < 1 ||
         atomic_load(&startDeferredGen) != curGen) {
    video_pump(); assert(now_s() < deadline); usleep(2000);
  }
  assert(video_state() != VID_ERROR);
  /* Complete the in-flight pre-start seek -> video_pump retries Q_START once and starts cleanly. */
  done[0](token[0]);
  while (atomic_load(&startCalls) < 2 || video_state() != VID_PLAYING) {
    video_pump(); assert(now_s() < deadline); usleep(2000);
  }
  assert(video_state() == VID_PLAYING && !video_settling());
  video_unload();
  while (!q_idle()) usleep(3000);
  puts("passed pre-start seek refusal and start-during-seek recovery");
}
int main(void) {
  lib = (void *)1;
  P.create = create; P.set_uri = set_uri; P.prepare_async = prepare;
  P.set_play_position = seek; P.get_play_position = position;
  P.get_duration = duration; P.start = start; P.get_state = state;
  video_load_resume("http://127.0.0.1:1/fixture", bookmark);
  double deadline = now_s() + 5;
  while (atomic_load(&reads) < 10) {
    video_pump();
    assert(!video_live() && !video_resume_moving() && now_s() < deadline);
    usleep(3000);
  }
  atomic_store(&advance, 1);
  while (!video_resume_moving()) {
    video_pump(); assert(now_s() < deadline);
    usleep(3000);
  }
  assert(video_live() && video_state() == VID_PLAYING && video_time() >= 53);
  pthread_mutex_lock(&qmu); assert(startupPolls == 0); pthread_mutex_unlock(&qmu);
  video_seek(42);
  assert(!video_resume_moving());
  video_unload();
  assert(!video_live() && !video_resume_moving());
  puts("passed native worker delayed motion, failed read, polling stop, corrective seek and unload");
  while (!q_idle()) { assert(now_s() < deadline); usleep(3000); }
  cold_and_seeks();
  playback_fixes();
  resolving_state();
  prestart_seek_recovery();
  return 0;
}
