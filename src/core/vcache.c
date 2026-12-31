/* Single-file HTTP(S) video for the Tizen player.
   - Rolling video cache lives ONLY on USB (<usb>/video-cache-v1).
   - Small resume data (512 MiB cap, 192 MiB free floor) lives on internal TV
     storage (<dataDir>/resume-cache-v1): one-time 24 MiB opening + 2 MiB tail
     + startup blocks + [-4, +48 MiB] bookmark snapshots saved on Back, source
     switch, background, or 60 s pause (>= 20 min apart, max 2 per viewing).
   - No-USB mode keeps only a shrinkable [-4, +48 MiB] RAM buffer with
     curl_easy_pause backpressure (zero steady-state flash writes).
   - Resume reads internal TV store first, then USB, then network. */
#include "core/vcache.h"
#include "core/vcrange.h"
#include "core/net.h"
#include "core/profiles.h"
#include "core/store.h"
#include "core/usb.h"
#include "sha256.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#define MIB 1048576LL
#define SAMPLE (64 * 1024)
#define CLIENTS 12
#define LANES 2
#define SEND_SIZE (128 * 1024)
#define GET_WINDOW (64 * MIB)
#define PENDING 2
#define LEAD_BYTES (4 * MIB)
#define ASSIST_BYTES (LEAD_BYTES - 128 * 1024)
#define RATE_SAMPLE MIB
#define DIRECT_MAX 8192
#define PROBE_TIME 25
#define READ_TIME 20
#define SIDE_FLIGHTS 4
#define SIDE_CACHE_MAX (2 * MIB)
#define RECHECK_AFTER 86400 /* refresh 30-day TorBox window daily during marathon sessions */
#define RENEW_WAIT_S 15.0   /* max wait for sb_renew_stream() (12 s HTTP timeout + slack) */
#define HINT_BYTES (48 * MIB)
#define HINT_BEFORE (16 * MIB)

#define RESUME_LIMIT_MB 512
#define HEAD_KEEP (24 * MIB)
#define TAIL_KEEP (2 * MIB)
#define RAM_BEHIND (4 * MIB)
#define RAM_AHEAD (48 * MIB)
#define RAM_MAX_BLOCKS 26  /* 52 MiB = 4 MiB behind + 48 MiB ahead */
#define RAM_TRIM_LVL1 18   /* 36 MiB: stays above AVPlay's ~26 MiB internal read-ahead so bm never evicts */
#define RAM_TRIM_STEP 16   /* 32 MiB floor for soft TV LowMemory step-down */
#define RAM_TRIM_LVL2 4    /* 8 MiB under critical OOM pressure only */
#define RAM_GROW_DELAY_S 30.0
#define PAUSE_SAVE_WAIT_S 60.0
#define PAUSE_SAVE_GAP_S 1200.0 /* 20 minutes between pause saves */
#define PAUSE_SAVE_MAX 2        /* at most 2 pause saves per viewing */
#define SNAP_MIN_MOVE_MS 10000LL
#define SNAP_SHUTDOWN_BUDGET_S 1.5
#define SNAP_BG_BUDGET_S 1.5
#define SNAP_CLOSE_BUDGET_S 4.0

/* Weak defaults so standalone test binaries (cache_driver, benchmark) that do
   not link usb.c or store.c still link cleanly. Real app overrides all four. */
__attribute__((weak)) int usb_drive(UsbDrive *out) { (void)out; return 0; }
__attribute__((weak)) unsigned usb_serial(void) { return 0; }
__attribute__((weak)) void store_root_set(const char *k, const char *v) { (void)k; (void)v; }
__attribute__((weak)) void store_flush(void) {}
__attribute__((weak)) int net_pipe_run_ex(NetPipe *p, const char *url, const char *headers, NetHdrSink hs,
                                          NetSink sink, void *ud, char *effective, size_t cap, int followRedirects) {
  (void)followRedirects;
  return net_pipe_run(p, url, headers, hs, sink, ud, effective, cap);
}

enum { TRANSIENT, STRONG, TORBOX };
enum { VC_RENEW_NONE, VC_RENEW_NEEDED, VC_RENEW_READY, VC_RENEW_FAILED };
typedef struct Session Session;
typedef struct {
  Session *s;
  int fd, primary, waiting;
  unsigned seq;
} Client;
typedef struct { NetPipe *net; int busy; } Lane;
typedef struct { unsigned char *data; long long at; int len; } Pending;
typedef struct {
  long long start;
  int len;
  unsigned char *data; /* individually malloc(VCS_BLOCK) so trim returns RAM to OS */
} RamSlot;
typedef struct {
  NetPipe *net;
  unsigned char *data;
  long long from;
  unsigned change;
  int busy, cancel, received, result;
  double solo, retry;
} Assist;
typedef struct {
  long long start, end;
  int filled, done, failed, refs;
  double doneAt;
  unsigned char *buf;
} SideFlight;
typedef struct {
  long long start, total, headTotal;
  int len, cap, state; /* 0 none, 1 fetching, 2 done-unverified, 3 verified, 4 saved/freed, -1 dropped */
  int started, fallbackTried, suffixFailed, cancel, saved, reval, noStore, code, gotData;
  unsigned gen;
  double startedAt, lastDataAt;
  char url[DIRECT_MAX], etag[256], modified[96];
  VcReply reply;
  unsigned char *buf;
} EarlyTail;
struct Session {
  /* Immutable after publication. */
  unsigned serial;
  long long addonSize;
  char url[SB_URL_MAX], headers[512], filename[256], play[96], read[96];
  VcsHash scope, request;
  int persist, provider, format;
  double resume;
  int useUsb, useResume, usbActive, resumeActive;
  /* Protected by mu, including publication and ownership of temp/RAM bytes.
     No disk, HTTP, blocking send or join while holding mu. */
  int refs, stopped, listener, serving, verified, discard, usbLost;
  int renewState, renewAttempts;
  char renewUrl[SB_URL_MAX];
  VcsHash renewRequest;
  double lastRenewAt;
  Client client[CLIENTS];
  HpTapOps tap;
  void *tapUser;
  Lane lane[LANES];
  char direct[DIRECT_MAX], etag[256], modified[96];
  VcacheStats info;
  unsigned seq, leader, change;
  long long size, want, cursor, mark, ms, tempStart, next, fetching;
  int markExact;
  unsigned char *temp;
  int tempLen, startupBlocks;
  Pending pending[PENDING];
  /* No-USB shrinkable RAM resume ring (allocated ONLY when !useUsb). */
  RamSlot ram[RAM_MAX_BLOCKS];
  int ramCount, ramCapBlocks, ramCeiling, snapSaving;
  double ramTrimAt;
  /* Snapshot tracking (Back, source switch, background, 60 s pause). */
  long long lastSnapMs;
  double pausedSince, lastPauseSaveAt;
  int pauseSavedThisPause, pauseSaveCount, bgSnapDone;
  Assist assist;
  pthread_t writer;
  int async, first, count, drain, failed;
  unsigned written;
  double sampleAt, lastData;
  long long sampleBytes;
  double begin, lastAdvance, verifiedAt;
  int64_t recheckAt;
  long long hint, hintLast;
  unsigned hintSeq;
  double hintAt, hintUntil, hintBackoffUntil;
  int hintFetching, hintFull, tailBusy;
  EarlyTail et;
  SideFlight sf[SIDE_FLIGHTS];
  char changedWhy[48];
};
static int spawn(void *(*entry)(void *), void *ud);
static int spawn_joinable(pthread_t *t, void *(*entry)(void *), void *ud);
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t publishing = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
typedef struct {
  char host[256];
  double at;
  double lastTlsMs;
} ProbeState;

static struct {
  Session *active;
  pthread_t worker;
  VcsStore *resumeStore;
  VcsStore *usbStore;
  int started, quit, shuttingDown, background, live, limit, configure, purge, notify, result;
  int available, resumeReady, usbReady, usbWanted, usbDirty, bgRenewEnabled;
  int migrateLegacy, migratedDone;
  unsigned serial, usbSeen;
  long long ramBytes;
  char root[1024], usbPath[512], usbId[96], clearGen[32];
  NetPipe *workNet, *probeNet;
  ProbeState probeState;
} G;

static double mono(void) {
  struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec * 1e-9;
}
static void wait_ms(int ms) {
  struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
  ts.tv_nsec += (long)ms * 1000000;
  if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
  pthread_cond_timedwait(&cv, &mu, &ts);
}
static int alive(Session *s) { return !s->stopped && !s->info.error; } /* under mu */
static int hinting(Session *s) { return s->hint >= 0 && !s->hintFull && mono() < s->hintUntil; }
static int near_hint(Session *s, long long pos) { return s->hint >= 0 && pos >= s->hint - HINT_BEFORE && pos < s->hint + HINT_BYTES; }
static void note_changed(Session *s, const char *why) {
  if (!s || !why || !*why) return;
  pthread_mutex_lock(&mu);
  if (!s->changedWhy[0]) snprintf(s->changedWhy, sizeof s->changedWhy, "%s", why);
  pthread_mutex_unlock(&mu);
}
static void fail_locked(Session *s, int reason) {
  if (alive(s)) {
    s->info.error = reason;
    if (reason == VC_CHANGED) s->discard = 1;
    if (reason == VC_CHANGED && s->changedWhy[0])
      fprintf(stderr, "[vcache] bypass %d (%s)\n", reason, s->changedWhy);
    else
      fprintf(stderr, "[vcache] bypass %d\n", reason);
    pthread_cond_broadcast(&cv);
  }
}
static void fail_session(Session *s, int reason) {
  pthread_mutex_lock(&mu); fail_locked(s, reason); pthread_mutex_unlock(&mu);
}
static void gen_clear_id(char out[32]) {
  unsigned char r[8] = {0};
  int got = 0;
  int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  if (fd >= 0) {
    got = read(fd, r, sizeof r) == (ssize_t)sizeof r;
    close(fd);
  }
  if (!got) {
    uint64_t v = (uint64_t)time(NULL) ^ ((uint64_t)(uintptr_t)out << 17) ^ ((uint64_t)getpid() << 32);
    for (int i = 0; i < 8; i++) { v = v * 6364136223846793005ULL + 1442695040888963407ULL; r[i] = (unsigned char)(v >> 56); }
  }
  for (int i = 0; i < 8; i++) snprintf(out + i * 2, 3, "%02x", r[i]);
  out[16] = 0;
}

/* ---- No-USB shrinkable RAM resume ring helpers (all mutations under mu) ---- */
static void ram_free_list(unsigned char **ptrs, int n) {
  for (int i = 0; i < n; i++) free(ptrs[i]);
}
static int ram_victim_locked(const Session *s) {
  long long cur = s->cursor >= 0 ? s->cursor : 0;
  long long actual = cur;
  if (s->mark >= 0 && cur >= s->mark - RAM_BEHIND && cur <= s->mark + RAM_AHEAD + 16 * MIB)
    actual = s->mark;
  long long keepLo = actual > RAM_BEHIND ? actual - RAM_BEHIND : 0;
  long long curHi = cur + 6 * MIB;
  int chosen = -1, bestRank = 10;
  long long bestDist = -1;
  for (int i = 0; i < s->ramCount; i++) {
    const RamSlot *r = &s->ram[i];
    long long end = r->start + r->len;
    int rank;
    long long dist;
    if (end <= keepLo) {
      rank = 0; dist = keepLo - end; /* behind [-4 MiB]: evict oldest first */
    } else if (r->start >= actual + RAM_AHEAD && r->start >= curHi) {
      rank = 1; dist = r->start - actual; /* beyond both resume window and active cursor */
    } else if (r->start < actual) {
      rank = 2; dist = actual - r->start; /* [-4 MiB, bm): evict oldest behind bookmark */
    } else if (r->start >= curHi) {
      rank = 3; dist = r->start - curHi; /* beyond [cur, cur+6 MiB): evict farthest ahead */
    } else {
      /* Contiguous live span [bm, cur+6 MiB): never punch a hole in the middle!
         Only reached under extreme OOM trim; evict oldest (smallest offset) first. */
      rank = 4; dist = curHi - r->start;
    }
    if (rank < bestRank || (rank == bestRank && dist > bestDist)) {
      chosen = i; bestRank = rank; bestDist = dist;
    }
  }
  return chosen;
}
/* Detach excess RAM slots under mu and collect pointers to free outside mu. */
static int ram_detach_excess_locked(Session *s, unsigned char *toFree[RAM_MAX_BLOCKS]) {
  int nf = 0;
  if (s->snapSaving) return 0;
  int cap = s->ramCapBlocks;
  if (cap < 0) cap = 0;
  if (cap > RAM_MAX_BLOCKS) cap = RAM_MAX_BLOCKS;
  while (s->ramCount > cap && nf < RAM_MAX_BLOCKS) {
    int vi = ram_victim_locked(s);
    if (vi < 0) break;
    toFree[nf++] = s->ram[vi].data;
    G.ramBytes -= VCS_BLOCK;
    if (G.ramBytes < 0) G.ramBytes = 0;
    s->ramCount--;
    if (vi < s->ramCount) s->ram[vi] = s->ram[s->ramCount];
    memset(&s->ram[s->ramCount], 0, sizeof s->ram[0]);
  }
  return nf;
}
static void ram_put(Session *s, long long pos, const unsigned char *data, int len) {
  if (len <= 0 || len > VCS_BLOCK) return;
  unsigned char *fresh = NULL, *toFree[RAM_MAX_BLOCKS];
  int nf = 0;
  pthread_mutex_lock(&mu);
  /* Remove any existing slots overlapped by [pos, pos+len). */
  int dst = 0;
  for (int i = 0; i < s->ramCount; i++) {
    RamSlot r = s->ram[i];
    if (r.start < pos + len && r.start + r.len > pos) {
      if (!fresh && r.data) { fresh = r.data; }
      else if (r.data && nf < RAM_MAX_BLOCKS) { toFree[nf++] = r.data; G.ramBytes -= VCS_BLOCK; }
    } else {
      s->ram[dst++] = r;
    }
  }
  s->ramCount = dst;
  int cap = s->ramCapBlocks;
  if (cap <= 0) {
    if (fresh && nf < RAM_MAX_BLOCKS) { toFree[nf++] = fresh; G.ramBytes -= VCS_BLOCK; }
    if (G.ramBytes < 0) G.ramBytes = 0;
    pthread_mutex_unlock(&mu);
    ram_free_list(toFree, nf);
    return;
  }
  if (!fresh && s->ramCount >= cap) {
    int vi = ram_victim_locked(s);
    if (vi >= 0) {
      fresh = s->ram[vi].data;
      s->ramCount--;
      if (vi < s->ramCount) s->ram[vi] = s->ram[s->ramCount];
      memset(&s->ram[s->ramCount], 0, sizeof s->ram[0]);
    }
  }
  int needAlloc = !fresh && s->ramCount < cap;
  pthread_mutex_unlock(&mu);
  if (needAlloc) fresh = malloc(VCS_BLOCK);
  if (!fresh) { ram_free_list(toFree, nf); return; }
  memcpy(fresh, data, (size_t)len);
  pthread_mutex_lock(&mu);
  if (needAlloc) G.ramBytes += VCS_BLOCK;
  if (s->ramCount < RAM_MAX_BLOCKS) {
    s->ram[s->ramCount++] = (RamSlot){pos, len, fresh};
  } else {
    if (nf < RAM_MAX_BLOCKS) toFree[nf++] = fresh;
    G.ramBytes -= VCS_BLOCK;
  }
  nf += ram_detach_excess_locked(s, toFree + nf);
  if (G.ramBytes < 0) G.ramBytes = 0;
  pthread_mutex_unlock(&mu);
  ram_free_list(toFree, nf);
}
static int ram_read_locked(const Session *s, long long pos, unsigned char *p, int n) {
  for (int i = 0; i < s->ramCount; i++) {
    const RamSlot *r = &s->ram[i];
    if (pos < r->start || pos >= r->start + r->len) continue;
    int off = (int)(pos - r->start);
    int take = r->len - off;
    if (take > n) take = n;
    memcpy(p, r->data + off, (size_t)take);
    return take;
  }
  return 0;
}
static void release(Session *s) {
  pthread_mutex_lock(&mu);
  int last = --s->refs == 0;
  if (last) {
    for (int i = 0; i < s->ramCount; i++) {
      if (s->ram[i].data) { G.ramBytes -= VCS_BLOCK; }
    }
    if (G.ramBytes < 0) G.ramBytes = 0;
  }
  pthread_mutex_unlock(&mu);
  if (!last) return;
  if (s->tap.ref) s->tap.ref(s->tapUser, -1);
  for (int i = 0; i < LANES; i++) net_pipe_free(s->lane[i].net);
  for (int i = 0; i < PENDING; i++) free(s->pending[i].data);
  for (int i = 0; i < s->ramCount; i++) free(s->ram[i].data);
  net_pipe_free(s->assist.net); free(s->assist.data);
  free(s->et.buf);
  for (int i = 0; i < SIDE_FLIGHTS; i++) free(s->sf[i].buf);
  free(s->temp); free(s);
  pthread_mutex_lock(&mu); G.live--; pthread_cond_broadcast(&cv); pthread_mutex_unlock(&mu);
}
static VcsHash digest(const void *p, size_t n) {
  VcsHash d; SHA256_CTX h; sha256_init(&h);
  sha256_update(&h, p, n); sha256_final(&h, d.b); return d;
}
static VcsHash fields(const char *const *values, int n) {
  VcsHash d; SHA256_CTX h; sha256_init(&h);
  for (int i = 0; i < n; i++) {
    const char *v = values[i] ? values[i] : "";
    sha256_update(&h, (const unsigned char *)v, strlen(v) + 1);
  }
  sha256_final(&h, d.b); return d;
}
static int equal(const VcsHash *a, const VcsHash *b) { return !memcmp(a, b, sizeof *a); }
static int extract_host(const char *url, char out[256]) {
  out[0] = 0;
  if (!url) return 0;
  const char *p = strstr(url, "://"); if (!p) return 0;
  p += 3;
  size_t n = strcspn(p, ":/?#");
  if (!n || n >= 256) return 0;
  memcpy(out, p, n); out[n] = 0;
  return 1;
}
static int same_url_host(const char *host, const char *url) {
  char h[256];
  return host && host[0] && extract_host(url, h) && !strcasecmp(host, h);
}
static void combine_freshness(VcsFile *f, const VcReply *r, int provider) {
  int rev = 0;
  long long fresh = vc_fresh_seconds(r, provider, f->checked, &rev);
  if (rev) { f->revalidate = 1; f->freshUntil = 0; return; }
  if (f->revalidate) return;
  long long until = fresh > 0 ? f->checked + fresh : 0;
  if (!until) f->freshUntil = 0;
  else if (!f->freshUntil || until < f->freshUntil) f->freshUntil = until;
}

/* Save any overlap of [pos, pos+len) with opening 24 MiB (scaled only on constrained
   stores < 480 MiB) or tail 2 MiB ONCE to the internal TV resume store (startup=1).
   Never fails live playback. */
static void save_head_tail_once(Session *s, long long pos, const unsigned char *data, int len) {
  if (!s->resumeActive || !s->persist || len <= 0 || s->size <= 0) return;
  long long rcap = vcs_s_capacity_bytes(G.resumeStore);
  long long headKeep = rcap >= 480 * MIB ? HEAD_KEEP : rcap >= 240 * MIB ? 12 * MIB : 4 * MIB;
  /* Opening 0..headKeep */
  if (pos < headKeep) {
    long long end = pos + len < headKeep ? pos + len : headKeep;
    int take = (int)(end - pos);
    if (take > 0 && !vcs_s_has_range(G.resumeStore, s->serial, pos, take))
      vcs_s_put(G.resumeStore, s->serial, pos, data, take, 1);
  }
  /* Last 2 MiB */
  long long tailStart = s->size > TAIL_KEEP ? s->size - TAIL_KEEP : 0;
  if (pos + len > tailStart) {
    long long a = pos > tailStart ? pos : tailStart;
    long long b = pos + len < s->size ? pos + len : s->size;
    int take = (int)(b - a);
    if (take > 0 && !vcs_s_has_range(G.resumeStore, s->serial, a, take))
      vcs_s_put(G.resumeStore, s->serial, a, data + (a - pos), take, 1);
  }
}

/* ---- Snapshot saving (outward from bookmark, [-4, +48 MiB], crash-safe) ---- */
typedef struct {
  long long start;
  int len;
} SnapSlice;
typedef struct {
  Session *s;
  SnapSlice slices[RAM_MAX_BLOCKS + 4];
  int count;
} SnapCtx;

static int read_snapshot_source(Session *s, long long pos, unsigned char *buf, int len) {
  int got = 0;
  while (got < len) {
    int n = 0;
    pthread_mutex_lock(&mu);
    int usbOk = s->usbActive && !s->usbLost;
    for (int i = -1; i < s->count; i++) {
      Pending b = i < 0 ? (Pending){s->temp, s->tempStart, s->tempLen} :
                          s->pending[(s->first + i) % PENDING];
      if (!b.data || b.len <= 0 || pos + got < b.at || pos + got >= b.at + b.len) continue;
      int off = (int)(pos + got - b.at);
      n = b.len - off;
      if (n > len - got) n = len - got;
      memcpy(buf + got, b.data + off, (size_t)n);
      break;
    }
    if (!n && !s->usbActive) n = ram_read_locked(s, pos + got, buf + got, len - got);
    pthread_mutex_unlock(&mu);
    if (!n && usbOk) n = vcs_s_read(G.usbStore, s->serial, pos + got, buf + got, len - got);
    if (!n && s->resumeActive) n = vcs_s_read(G.resumeStore, s->serial, pos + got, buf + got, len - got);
    if (n <= 0) break;
    got += n;
  }
  return got;
}
static int snap_fetch_cb(void *ud, int idx, long long *offset, unsigned char *buf) {
  SnapCtx *c = ud;
  if (idx < 0 || idx >= c->count) return 0;
  *offset = c->slices[idx].start;
  int want = c->slices[idx].len;
  int got = read_snapshot_source(c->s, *offset, buf, want);
  return got == want ? got : -1;
}
/* Find contiguous available bytes around `bm` in [winLo, winHi) from RAM/temp (no-USB)
   or USB/temp (USB), plus resume store, without doing any network I/O. */
static int source_has_byte(Session *s, long long pos, long long *runEnd) {
  long long best = pos;
  pthread_mutex_lock(&mu);
  int usbOk = s->usbActive && !s->usbLost;
  for (int i = -1; i < s->count; i++) {
    Pending b = i < 0 ? (Pending){s->temp, s->tempStart, s->tempLen} :
                        s->pending[(s->first + i) % PENDING];
    if (b.data && b.len > 0 && b.at <= pos && b.at + b.len > pos) {
      long long hi = b.at + b.len;
      if (hi > best) best = hi;
    }
  }
  if (!s->usbActive) {
    for (int i = 0; i < s->ramCount; i++) {
      if (s->ram[i].start <= pos && s->ram[i].start + s->ram[i].len > pos) {
        long long hi = s->ram[i].start + s->ram[i].len;
        if (hi > best) best = hi;
      }
    }
  }
  pthread_mutex_unlock(&mu);
  if (best == pos && usbOk) {
    long long e = pos, g = vcs_s_gap(G.usbStore, s->serial, pos, &e);
    if (g > best) best = g;
  }
  if (best == pos && s->resumeActive) {
    long long e = pos, g = vcs_s_gap(G.resumeStore, s->serial, pos, &e);
    if (g > best) best = g;
  }
  *runEnd = best;
  return best > pos;
}
static int pause_save_due_locked(const Session *s, double now) {
  if (!s->resumeActive || !s->verified || !s->persist || s->discard) return 0;
  if (s->pausedSince <= 0 || s->pauseSavedThisPause || s->pauseSaveCount >= PAUSE_SAVE_MAX) return 0;
  if (now - s->pausedSince < PAUSE_SAVE_WAIT_S) return 0;
  if (s->lastPauseSaveAt > 0 && now - s->lastPauseSaveAt < PAUSE_SAVE_GAP_S) return 0;
  if (s->ms < 0 || (s->lastSnapMs >= 0 && llabs(s->ms - s->lastSnapMs) < SNAP_MIN_MOVE_MS)) return 0;
  return 1;
}
static int save_bookmark_snapshot(Session *s, double maxSeconds, const char *why) {
  if (!s->resumeActive || !s->persist) return 0;
  pthread_mutex_lock(&mu);
  if (!s->verified || s->discard || s->ms < 0) { pthread_mutex_unlock(&mu); return 0; }
  long long bm = s->mark >= 0 ? s->mark : s->cursor;
  long long ms = s->ms, size = s->size, lastMs = s->lastSnapMs;
  if (bm < 0 || bm >= size || (lastMs >= 0 && llabs(ms - lastMs) < SNAP_MIN_MOVE_MS)) {
    pthread_mutex_unlock(&mu);
    return 0;
  }
  s->snapSaving = 1;
  pthread_mutex_unlock(&mu);

  long long winLo = bm > RAM_BEHIND ? bm - RAM_BEHIND : 0;
  long long winHi = bm + RAM_AHEAD < size ? bm + RAM_AHEAD : size;
  /* Walk forward from bm to find contiguous available forward run up to winHi. */
  long long availHi = bm;
  while (availHi < winHi) {
    long long re = availHi;
    if (!source_has_byte(s, availHi, &re)) break;
    availHi = re < winHi ? re : winHi;
  }
  /* Walk backward in 2 MiB steps from bm to find contiguous available backward run down to winLo. */
  long long anchor = (bm / VCS_BLOCK) * VCS_BLOCK;
  if (anchor < winLo) anchor = winLo;
  long long availLo = bm;
  if (availHi > bm) {
    long long probeLo = anchor;
    while (probeLo < bm) {
      long long re = probeLo;
      if (!source_has_byte(s, probeLo, &re) || re <= probeLo) { probeLo = bm; break; }
      if (re >= bm) break;
      probeLo = re;
    }
    if (probeLo < bm) {
      availLo = anchor;
      while (availLo > winLo) {
        long long step = availLo - VCS_BLOCK >= winLo ? availLo - VCS_BLOCK : winLo;
        long long cur = step;
        while (cur < availLo) {
          long long re = cur;
          if (!source_has_byte(s, cur, &re) || re <= cur) break;
          cur = re;
        }
        if (cur >= availLo) availLo = step;
        else break;
      }
    }
  }

  SnapCtx ctx = {.s = s, .count = 0};
  if (availHi > bm) {
    long long midStart = (bm / VCS_BLOCK) * VCS_BLOCK;
    if (midStart < availLo) midStart = availLo;
    long long midEnd = midStart + VCS_BLOCK;
    if (midEnd > availHi) midEnd = availHi;
    if (midEnd > midStart) ctx.slices[ctx.count++] = (SnapSlice){midStart, (int)(midEnd - midStart)};
    /* Order slices outward from the bookmark: +1, -1, +2, -2, +3, +4, ... */
    long long fwd = midEnd, bwd = midStart;
    while ((fwd < availHi || bwd > availLo) && ctx.count < RAM_MAX_BLOCKS + 4) {
      if (fwd < availHi) {
        long long e = fwd + VCS_BLOCK < availHi ? fwd + VCS_BLOCK : availHi;
        ctx.slices[ctx.count++] = (SnapSlice){fwd, (int)(e - fwd)};
        fwd = e;
      }
      if (bwd > availLo && ctx.count < RAM_MAX_BLOCKS + 4) {
        long long st = bwd - VCS_BLOCK > availLo ? bwd - VCS_BLOCK : availLo;
        ctx.slices[ctx.count++] = (SnapSlice){st, (int)(bwd - st)};
        bwd = st;
      }
    }
  }

  int saved = 0;
  if (ctx.count > 0) {
    saved = vcs_s_commit_snapshot(G.resumeStore, s->serial, bm, ms,
                                  snap_fetch_cb, &ctx, ctx.count, maxSeconds);
    if (saved > 0) {
      fprintf(stderr, "[vcache] resume snapshot (%s): %d blocks around %.0f s (%.1f MiB window)\n",
              why, saved, ms / 1000.0, (availHi - availLo) / (double)MIB);
    }
  }

  unsigned char *toFree[RAM_MAX_BLOCKS];
  int nf = 0, rcSnap = 0, capSnap = 0;
  pthread_mutex_lock(&mu);
  rcSnap = s->ramCount;
  capSnap = s->ramCapBlocks;
  s->snapSaving = 0;
  if (saved > 0) s->lastSnapMs = ms;
  nf = ram_detach_excess_locked(s, toFree);
  pthread_mutex_unlock(&mu);
  if (ctx.count == 0) {
    fprintf(stderr, "[vcache] resume snapshot (%s): 0 blocks around %.0f s (bm %lld not buffered, ram %d/%d)\n",
            why, ms / 1000.0, bm, rcSnap, capSnap);
  }
  ram_free_list(toFree, nf);
  return saved > 0;
}

/* Network exchange. Check the final response's exact interval and identity
   before making any body bytes visible. */
typedef struct {
  Session *s;
  NetPipe *net;
  char *direct;
  const char *urlOverride; /* non-NULL while probing a renewed URL before verification */
  unsigned change;
  double deadline;
} Check;
typedef struct {
  Session *s;
  VcReply reply;
  long long from, end, pos;
  unsigned change;
  Check *probe;
  int producer, helper, checked, invalid, pivot, interrupted;
  int paused, wasPaused, pauseSnap, hinted;
  int openingHead, isEarlyTail, earlyNoRedir, isSuffix, headTotalSeen;
  unsigned etGen;
  char curHopUrl[DIRECT_MAX];
  SideFlight *sf;
  unsigned char *out;
  const char *invalidWhy;
  double at, last, firstData;
} Transfer;

/* Merge sorted ranges from two VcsWindow/RamSlot sources into one VcsWindow. */
static void add_span(long long (*spans)[2], int *n, int cap, long long a, long long b) {
  if (b <= a || *n >= cap) return;
  spans[*n][0] = a; spans[*n][1] = b; (*n)++;
}
static void build_merged_window(Session *s, long long at, VcsWindow *out) {
  memset(out, 0, sizeof *out);
  long long spans[VCS_MAX_RANGES * 2 + RAM_MAX_BLOCKS + 4][2];
  int ns = 0, cap = (int)(sizeof spans / sizeof spans[0]);
  VcsWindow rw = {0}, uw = {0};
  if (s->resumeActive) {
    vcs_s_window(G.resumeStore, s->serial, at, &rw);
    for (int i = 0; i < rw.count; i++) add_span(spans, &ns, cap, rw.ranges[i].start, rw.ranges[i].end);
  }
  if (s->usbActive) {
    vcs_s_window(G.usbStore, s->serial, at, &uw);
    for (int i = 0; i < uw.count; i++) add_span(spans, &ns, cap, uw.ranges[i].start, uw.ranges[i].end);
  }
  pthread_mutex_lock(&mu);
  long long sz = s->size;
  long long ramCap = (long long)s->ramCapBlocks * VCS_BLOCK;
  if (!s->usbActive) {
    for (int i = 0; i < s->ramCount; i++)
      add_span(spans, &ns, cap, s->ram[i].start, s->ram[i].start + s->ram[i].len);
  }
  if (s->temp && s->tempLen > 0) add_span(spans, &ns, cap, s->tempStart, s->tempStart + s->tempLen);
  pthread_mutex_unlock(&mu);

  /* Insertion sort spans by start (ns <= 94). */
  for (int i = 1; i < ns; i++) {
    long long a = spans[i][0], b = spans[i][1];
    int j = i - 1;
    while (j >= 0 && spans[j][0] > a) { spans[j + 1][0] = spans[j][0]; spans[j + 1][1] = spans[j][1]; j--; }
    spans[j + 1][0] = a; spans[j + 1][1] = b;
  }
  out->size = sz ? sz : (uw.size ? uw.size : rw.size);
  out->capacity = s->usbActive ? uw.capacity : ramCap;
  for (int i = 0; i < ns; i++) {
    long long a = spans[i][0], b = spans[i][1];
    if (out->count && out->ranges[out->count - 1].end >= a) {
      if (b > out->ranges[out->count - 1].end) {
        out->cached += b - out->ranges[out->count - 1].end;
        out->ranges[out->count - 1].end = b;
      }
    } else if (out->count < VCS_MAX_RANGES) {
      out->ranges[out->count].start = a;
      out->ranges[out->count].end = b;
      out->count++;
      out->cached += b - a;
    }
  }
  if (s->usbActive && out->cached > out->capacity) out->cached = out->capacity;
  for (int i = 0; i < out->count; i++) {
    long long a = out->ranges[i].start, b = out->ranges[i].end;
    if (a <= at && b > at) { out->ahead = b - at; break; }
  }
}

static void snapshot(Session *s) {
  pthread_mutex_lock(&publishing);
  pthread_mutex_lock(&mu);
  long long at = s->mark >= 0 ? s->mark : s->cursor;
  long long ms = s->ms, cursor = s->cursor;
  long long hint = s->hint >= 0 && mono() < s->hintUntil ? s->hint : -1;
  long long cap = s->info.window.capacity;
  long long hintLen = HINT_BYTES < cap / 4 ? HINT_BYTES : cap / 4 > VCS_BLOCK ? cap / 4 : VCS_BLOCK;
  pthread_mutex_unlock(&mu);
  if (at < 0) at = 0;
  if (s->usbActive) {
    vcs_s_focus(G.usbStore, s->serial, cursor);
    vcs_s_hint(G.usbStore, s->serial, hint, hint >= 0 ? hint + hintLen : 0);
    if (ms >= 0) vcs_s_mark(G.usbStore, s->serial, at, ms);
  }
  if (s->resumeActive && ms >= 0) {
    vcs_s_mark(G.resumeStore, s->serial, at, ms);
  }
  VcsWindow w;
  build_merged_window(s, at, &w);
  pthread_mutex_lock(&mu);
  s->info.window = w;
  pthread_mutex_unlock(&mu);
  pthread_mutex_unlock(&publishing);
}

static void *persist_blocks(void *arg) {
  Session *s = arg;
  pthread_mutex_lock(&mu);
  for (;;) {
    while (!s->count && !s->drain) pthread_cond_wait(&cv, &mu);
    if (!s->count) break;
    Pending b = s->pending[s->first];
    pthread_mutex_unlock(&mu);
    save_head_tail_once(s, b.at, b.data, b.len);
    double start = mono();
    int ok = vcs_s_put(G.usbStore, s->serial, b.at, b.data, b.len, 0);
    float ms = (float)((mono() - start) * 1000);
    pthread_mutex_lock(&mu);
    if (ms > s->info.maxWriteMs) s->info.maxWriteMs = ms;
    if (!ok) {
      s->failed = 1;
      s->usbLost = 1;
      fail_locked(s, VC_USB_LOST);
      pthread_cond_broadcast(&cv);
      break;
    }
    s->first = (s->first + 1) % PENDING;
    s->count--; s->written++;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    snapshot(s);
    pthread_mutex_lock(&mu);
  }
  pthread_mutex_unlock(&mu);
  return NULL;
}
static void start_writer(Session *s) {
  if (!s->usbActive) return; /* no-USB mode uses RAM ring only, no rolling disk writer */
  for (int i = 0; i < PENDING; i++) {
    s->pending[i].data = malloc(VCS_BLOCK);
    if (!s->pending[i].data) return;
  }
  s->async = !pthread_create(&s->writer, NULL, persist_blocks, s);
}
static int commit(Session *s) {
  pthread_mutex_lock(&mu);
  long long pos = s->tempStart; int n = s->tempLen;
  if (!n) { pthread_mutex_unlock(&mu); return 1; }
  if (!s->usbActive) {
    /* No-USB mode: copy block into shrinkable RAM ring; save head/tail ONCE to TV flash. */
    unsigned char *tmp = s->temp;
    pthread_mutex_unlock(&mu);
    save_head_tail_once(s, pos, tmp, n);
    ram_put(s, pos, tmp, n);
    pthread_mutex_lock(&mu);
    s->tempStart += n; s->tempLen = 0; s->written++; pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    snapshot(s);
    return 1;
  }
  if (s->async) {
    while (s->count == PENDING && !s->failed) pthread_cond_wait(&cv, &mu);
    if (s->failed) { pthread_mutex_unlock(&mu); return 0; }
    Pending *slot = &s->pending[(s->first + s->count++) % PENDING];
    unsigned char *spare = slot->data;
    *slot = (Pending){s->temp, pos, n};
    s->temp = spare; s->tempStart += n; s->tempLen = 0;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    return 1;
  }
  pthread_mutex_unlock(&mu);
  save_head_tail_once(s, pos, s->temp, n);
  if (!vcs_s_put(G.usbStore, s->serial, pos, s->temp, n, 0)) {
    pthread_mutex_lock(&mu); s->usbLost = 1; fail_locked(s, VC_USB_LOST); pthread_mutex_unlock(&mu);
    return 0;
  }
  pthread_mutex_lock(&mu);
  s->tempStart += n; s->tempLen = 0; s->written++; pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
  snapshot(s);
  return 1;
}
static int append(Session *s, const unsigned char *p, size_t n) {
  while (n) {
    pthread_mutex_lock(&mu);
    int take = VCS_BLOCK - s->tempLen;
    if ((size_t)take > n) take = (int)n;
    memcpy(s->temp + s->tempLen, p, (size_t)take);
    s->tempLen += take; s->next += take;
    int full = s->tempLen == VCS_BLOCK;
    if (s->info.waiting || s->tempLen % SEND_SIZE < take) pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    if (full && !commit(s)) return 0;
    p += take; n -= (size_t)take;
  }
  return 1;
}
typedef struct {
  Session *s;
  unsigned gen;
  long long start, end;
  int isSuffix;
  char url[DIRECT_MAX];
} EarlyTailJob;
static void et_drop_locked(Session *s, unsigned char **toFree) {
  s->et.cancel = 1;
  s->et.state = -1;
  *toFree = s->et.buf;
  s->et.buf = NULL;
  s->et.len = 0;
  s->et.cap = 0;
  pthread_cond_broadcast(&cv);
}
static int et_on_data(const unsigned char *p, size_t n, void *ud);
static void et_on_header(const char *line, void *ud);
static void *early_tail_run(void *arg) {
  EarlyTailJob *job = arg;
  Session *s = job->s;
  unsigned char *buf = malloc(TAIL_KEEP);
  unsigned char *oldFree = NULL;
  NetPipe *net = net_pipe_new();
  int ok = 0, code = 0, noStore = 0, reval = 0, gotLen = 0;
  long long start = job->start, total = 0;
  VcReply rep;
  memset(&rep, 0, sizeof rep);
  if (buf && net) {
    for (int attempt = 0; attempt < 2; attempt++) {
      Transfer x = {.s = s, .from = job->start, .end = job->end, .pos = job->start, .out = buf,
                    .isEarlyTail = 1, .isSuffix = job->isSuffix, .earlyNoRedir = 1, .etGen = job->gen};
      char hdr[1024], eff[DIRECT_MAX];
      int hn;
      if (job->isSuffix)
        hn = snprintf(hdr, sizeof hdr, "Range: bytes=-%lld\nAccept-Encoding: identity\n%s", TAIL_KEEP, s->headers);
      else
        hn = snprintf(hdr, sizeof hdr, "Range: bytes=%lld-%lld\nAccept-Encoding: identity\n%s", job->start, job->end - 1, s->headers);
      ok = 0;
      if (hn > 0 && (size_t)hn < sizeof hdr) {
        x.at = x.last = mono();
        code = net_pipe_run_ex(net, job->url, hdr, et_on_header, et_on_data, &x, eff, sizeof eff, 0);
        rep = x.reply;
        noStore = rep.noStore;
        reval = rep.revalidate;
        if (code == 206 && x.checked && !x.invalid && !rep.noStore && !rep.bad &&
            x.pos == x.end && x.end > x.from && x.end - x.from <= TAIL_KEEP) {
          ok = 1;
          start = x.from;
          total = rep.total;
          gotLen = (int)(x.pos - x.from);
        }
      }
      if (ok || !job->isSuffix || attempt > 0) break;
      /* If suffix failed after head's Content-Range already arrived, immediately retry
         explicit Range in the same worker thread (no gap where state drops to -1). */
      int retryExplicit = 0;
      pthread_mutex_lock(&mu);
      s->et.suffixFailed = 1;
      if (job->gen == s->et.gen && alive(s) && !G.background && !s->et.cancel &&
          !s->et.fallbackTried && s->et.headTotal > 2 * SAMPLE) {
        long long hsz = s->et.headTotal;
        long long len = hsz < TAIL_KEEP ? hsz : TAIL_KEEP;
        s->et.fallbackTried = 1;
        s->et.gotData = 0;
        s->et.lastDataAt = mono();
        job->start = hsz - len;
        job->end = hsz;
        job->isSuffix = 0;
        retryExplicit = 1;
      }
      pthread_mutex_unlock(&mu);
      if (!retryExplicit) break;
    }
  }
  if (net) net_pipe_free(net);
  pthread_mutex_lock(&mu);
  if (job->gen == s->et.gen && alive(s) && !s->et.cancel) {
    if (ok) {
      oldFree = s->et.buf;
      s->et.buf = buf; buf = NULL;
      s->et.start = start;
      s->et.total = total;
      s->et.len = gotLen;
      s->et.cap = gotLen;
      s->et.code = code;
      s->et.noStore = noStore;
      s->et.reval = reval;
      s->et.reply = rep;
      strcpy(s->et.etag, rep.etag);
      strcpy(s->et.modified, rep.modified);
      s->et.state = 2;
    } else {
      if (job->isSuffix) s->et.suffixFailed = 1;
      oldFree = s->et.buf;
      s->et.buf = NULL; s->et.len = 0; s->et.cap = 0;
      s->et.state = -1;
      s->et.code = code;
    }
    pthread_cond_broadcast(&cv);
  }
  pthread_mutex_unlock(&mu);
  free(oldFree);
  free(buf);
  free(job);
  release(s);
  return NULL;
}
static void et_on_header(const char *line, void *ud) {
  Transfer *x = ud;
  vc_header(line, &x->reply);
}
static int et_on_data(const unsigned char *p, size_t n, void *ud) {
  Transfer *x = ud;
  Session *s = x->s;
  double now = mono();
  pthread_mutex_lock(&mu);
  int stop = !alive(s) || G.background || s->et.cancel;
  pthread_mutex_unlock(&mu);
  if (stop || now - x->last > 15 || now - x->at > PROBE_TIME) return 0;
  if (!p || !n) return 1;
  VcReply *r = &x->reply;
  if (r->code >= 300 && r->code < 400) return 0;
  if (!x->checked) {
    x->checked = 1;
    x->firstData = now;
    if (x->isSuffix) {
      if (!vc_suffix_range_ok(r, TAIL_KEEP)) { x->invalid = 1; return 0; }
      x->from = r->start;
      x->end = r->end;
      x->pos = r->start;
    } else if (!vc_reply_ok(r, x->from, x->end)) {
      x->invalid = 1; return 0;
    }
  }
  if (x->pos < x->from || x->pos > x->end || (long long)n > x->end - x->pos ||
      (x->pos - x->from) + (long long)n > TAIL_KEEP) {
    x->invalid = 1;
    return 0;
  }
  memcpy(x->out + (size_t)(x->pos - x->from), p, n);
  x->pos += (long long)n;
  x->last = now;
  pthread_mutex_lock(&mu);
  s->info.sideBytes += (long long)n;
  if (x->etGen == s->et.gen && !s->et.cancel) { s->et.gotData = 1; s->et.lastDataAt = now; }
  pthread_mutex_unlock(&mu);
  return 1;
}
static void maybe_launch_early_tail(Session *s, const char *cdnUrl, long long knownSize, int isFallback) {
  if (!s || !cdnUrl || !vc_torbox_cdn(cdnUrl)) return;
  pthread_mutex_lock(&mu);
  if (!alive(s) || G.background || s->et.cancel) { pthread_mutex_unlock(&mu); return; }
  if (!isFallback && s->et.started) { pthread_mutex_unlock(&mu); return; }
  if (isFallback && (s->et.fallbackTried || (s->et.started && !s->et.suffixFailed))) {
    pthread_mutex_unlock(&mu);
    return;
  }
  if (isFallback && knownSize <= 2 * SAMPLE) { pthread_mutex_unlock(&mu); return; }
  EarlyTailJob *job = calloc(1, sizeof *job);
  if (!job) { pthread_mutex_unlock(&mu); return; }
  job->s = s;
  strcpy(job->url, cdnUrl);
  if (knownSize > 2 * SAMPLE) {
    long long len = knownSize < TAIL_KEEP ? knownSize : TAIL_KEEP;
    job->start = knownSize - len;
    job->end = knownSize;
    job->isSuffix = 0;
  } else {
    job->start = 0;
    job->end = 0;
    job->isSuffix = 1;
  }
  job->gen = ++s->et.gen;
  s->et.started = 1;
  s->et.gotData = 0;
  s->et.startedAt = s->et.lastDataAt = mono();
  if (isFallback) s->et.fallbackTried = 1;
  s->et.state = 1;
  snprintf(s->et.url, sizeof s->et.url, "%s", cdnUrl);
  s->refs++;
  pthread_mutex_unlock(&mu);
  if (!spawn(early_tail_run, job)) {
    pthread_mutex_lock(&mu);
    if (job->gen == s->et.gen) { s->et.state = -1; pthread_cond_broadcast(&cv); }
    pthread_mutex_unlock(&mu);
    free(job);
    release(s);
  }
}
static void on_header(const char *line, void *ud) {
  Transfer *x = ud; vc_header(line, &x->reply);
  if (x->openingHead) {
    if (x->reply.code >= 300 && x->reply.code < 400) {
      char absLoc[DIRECT_MAX];
      if (vc_parse_location(x->curHopUrl, line, absLoc, sizeof absLoc)) {
        strcpy(x->curHopUrl, absLoc);
        if (vc_torbox_cdn(absLoc)) {
          pthread_mutex_lock(&mu);
          snprintf(x->s->et.url, sizeof x->s->et.url, "%s", absLoc);
          long long asz = x->s->addonSize;
          pthread_mutex_unlock(&mu);
          maybe_launch_early_tail(x->s, absLoc, asz, 0);
        }
      }
    } else if (!x->headTotalSeen && x->reply.code == 206 && x->reply.ranged &&
               !x->reply.bad && x->reply.total > 2 * SAMPLE) {
      x->headTotalSeen = 1;
      char cdn[DIRECT_MAX];
      int needFallback = 0;
      pthread_mutex_lock(&mu);
      if (!x->s->et.headTotal) x->s->et.headTotal = x->reply.total;
      strcpy(cdn, x->s->et.url);
      needFallback = x->s->et.suffixFailed && !x->s->et.fallbackTried;
      pthread_mutex_unlock(&mu);
      if (!cdn[0] && vc_torbox_cdn(x->curHopUrl)) strcpy(cdn, x->curHopUrl);
      if (cdn[0] && needFallback) maybe_launch_early_tail(x->s, cdn, x->reply.total, 1);
    }
  }
}
static int yield_check(Check *p) { /* under mu */
  return p && p->deadline && (G.background || p->s->change != p->change ||
         p->s->renewState != VC_RENEW_NONE ||
         mono() - p->s->lastAdvance >= 3 || p->s->want >= 0 ||
         p->s->info.waiting || mono() >= p->deadline);
}
static void ram_pause_bounds_locked(const Session *s, long long *pauseAt, long long *resumeAt) {
  int capB = s->ramCapBlocks;
  if (capB < 4) capB = 4;
  long long aheadCap = (long long)(capB > 2 ? capB - 2 : 2) * VCS_BLOCK;
  if (aheadCap > RAM_AHEAD) aheadCap = RAM_AHEAD;
  /* Anchor to s->mark only while the primary reader cursor is actually near s->mark.
     During startup (0..24 MiB), EOF MKV cue reads, or an unconfirmed seek, s->cursor
     is far from s->mark: anchor to s->cursor so those reads are never falsely paused. */
  long long cur = s->cursor >= 0 ? s->cursor : 0;
  long long anchor = cur;
  if (s->mark >= 0 && cur >= s->mark - RAM_BEHIND && cur <= s->mark + RAM_AHEAD + 16 * MIB)
    anchor = s->mark;
  long long hi = anchor + aheadCap;
  /* Always keep enough runway ahead of the active HTTP socket cursor so AVPlay's
     internal buffer never hits the pause wall and stalls waiting for curl to unpause,
     while never exceeding the current ring capacity under critical OOM trims. */
  long long minRunway = (long long)(capB > 2 ? capB - 1 : 2) * VCS_BLOCK;
  if (minRunway > 10 * MIB) minRunway = 10 * MIB;
  if (cur + minRunway > hi) hi = cur + minRunway;
  long long hyst = aheadCap >= 24 * MIB ? 12 * MIB : aheadCap / 2;
  if (hyst < 4 * MIB) hyst = 4 * MIB;
  long long lo = hi > hyst ? hi - hyst : hi / 2;
  long long minResume = minRunway > 6 * MIB ? 4 * MIB : 2 * MIB;
  if (lo < cur + minResume) lo = cur + minResume;
  if (lo > hi - VCS_BLOCK) lo = hi > VCS_BLOCK ? hi - VCS_BLOCK : hi;
  *pauseAt = hi;
  *resumeAt = lo;
}
static int on_data(const unsigned char *p, size_t n, void *ud) {
  Transfer *x = ud; Session *s = x->s;
  double now = mono();
  pthread_mutex_lock(&mu);
  int stop = !alive(s);
  if ((x->producer || x->helper) && (G.background || x->change != s->change ||
      (x->helper && s->assist.cancel))) x->pivot = 1;
  if ((!x->producer && !x->probe && (G.background || s->renewState != VC_RENEW_NONE)) ||
      (x->probe && !x->probe->urlOverride && s->renewState != VC_RENEW_NONE) ||
      yield_check(x->probe)) x->interrupted = 1;
  int ramMode = x->producer && !s->usbActive;
  int waitingNow = s->info.waiting;
  long long pauseAt = 0, resumeAt = 0;
  int wantPauseSnap = x->producer && pause_save_due_locked(s, now);
  if (ramMode) ram_pause_bounds_locked(s, &pauseAt, &resumeAt);
  pthread_mutex_unlock(&mu);
  if (wantPauseSnap) { x->pauseSnap = 1; return 0; }
  /* Never fire the 15 s stall abort while we intentionally paused the transfer! */
  if (stop || x->pivot || x->interrupted || (!x->paused && now - x->last > 15) ||
      (x->probe && now - x->at > PROBE_TIME)) return 0;
  if (!p || !n) {
    if (ramMode && x->paused) {
      if (x->pos < resumeAt || waitingNow > 0) {
        x->paused = 0;
        x->last = now; /* fresh 15 s stall budget after unpausing */
        return 1;
      }
      return NET_SINK_PAUSE;
    }
    return 1;
  }
  VcReply *r = &x->reply;
  if (r->code >= 300 && r->code < 400) return 1;
  if (!x->checked) {
    x->checked = 1;
    x->firstData = now;
    if (!vc_reply_ok(r, x->from, x->end)) {
      if (r->code == 200 || r->code == 206 || r->code == 416) {
        x->invalid = 1;
        x->invalidWhy = r->code == 200 ? "http_200" : r->code == 416 ? "http_416" : "reply_bad_206";
      }
      return 0;
    }
    if (!x->probe && (r->total != s->size || strcmp(r->etag, s->etag) ||
        (!s->etag[0] && strcmp(r->modified, s->modified)))) {
      x->invalid = 1;
      x->invalidWhy = r->total != s->size ? "mid_size" : strcmp(r->etag, s->etag) ? "mid_etag" : "mid_modified";
      return 0;
    }
    if (!x->probe || x->probe->deadline) {
      int rev = 0, prov = s->provider;
      if (!prov) {
        pthread_mutex_lock(&mu);
        prov = vc_torbox(x->probe ? x->probe->direct : s->direct);
        pthread_mutex_unlock(&mu);
      }
      long long nowSec = (long long)time(NULL);
      long long fresh = vc_fresh_seconds(r, prov, nowSec, &rev);
      long long cap = prov ? VC_TORBOX_FRESH_MAX : VC_OTHER_FRESH_MAX;
      if (rev || (fresh > 0 && fresh < cap)) {
        long long until = fresh > 0 && fresh < cap ? nowSec + fresh : 0;
        if (s->resumeActive) vcs_s_restrict(G.resumeStore, s->serial, until, rev);
        if (s->usbActive) vcs_s_restrict(G.usbStore, s->serial, until, rev);
      }
    }
  }
  if (x->pos < x->from || (long long)n > r->end - x->pos) { x->invalid = 1; x->invalidWhy = "range_bounds"; return 0; }
  /* No-USB RAM buffer full: pause curl BEFORE consuming (p, n) so libcurl
     re-delivers this exact chunk when unpaused (or cleanly break if pause unavailable). */
  if (ramMode && !x->hinted && !waitingNow && x->pos >= pauseAt) {
    if (net_pipe_can_pause()) {
      x->paused = 1;
      x->wasPaused = 1;
      return NET_SINK_PAUSE;
    }
    x->pivot = 1;
    return 0;
  }
    if (x->producer || x->helper) {
      if (x->helper) memcpy(x->out + (size_t)(x->pos - x->from), p, n);
      pthread_mutex_lock(&mu);
      if (x->helper) s->assist.received += (int)n;
      s->info.mediaBytes += (long long)n;
      s->sampleBytes += (long long)n;
      s->lastData = now;
      if (now - s->sampleAt >= 1) {
        s->info.mbps = (float)(8e-6 * s->sampleBytes / (now - s->sampleAt));
        s->sampleAt = now; s->sampleBytes = 0;
      }
      pthread_mutex_unlock(&mu);
      if (x->producer && !append(s, p, n)) return 0;
    } else {
      if (!x->probe) {
        pthread_mutex_lock(&mu); s->info.sideBytes += (long long)n; pthread_mutex_unlock(&mu);
      }
      if (x->sf) {
        memcpy(x->sf->buf + (size_t)(x->pos - x->sf->start), p, n);
        pthread_mutex_lock(&mu);
        x->sf->filled = (int)(x->pos - x->sf->start) + (int)n;
        pthread_cond_broadcast(&cv);
        pthread_mutex_unlock(&mu);
      } else {
        memcpy(x->out + (size_t)(x->pos - x->from), p, n);
      }
    }
  x->pos += (long long)n; x->last = now;
  return 1;
}
static int expired(int code) { return code == 400 || code == 401 || code == 403 || code == 404 || code == 410; }
static int fetch(NetPipe *net, Transfer *x) {
  Session *s = x->s;
  char *resolved = x->probe ? x->probe->direct : s->direct;
  char headers[1024], target[DIRECT_MAX], effective[DIRECT_MAX];
  int n = snprintf(headers, sizeof headers, "Range: bytes=%lld-%lld\nAccept-Encoding: identity\n%s%s%s%s",
      x->from, x->end - 1, !x->probe && s->etag[0] ? "If-Range: " : "",
      x->probe ? "" : s->etag, !x->probe && s->etag[0] ? "\n" : "", s->headers);
  if (n < 0 || (size_t)n >= sizeof headers) return 0;
  for (int pass = 0; pass < 2; pass++) {
    pthread_mutex_lock(&mu);
    const char *baseUrl = (x->probe && x->probe->urlOverride) ? x->probe->urlOverride : s->url;
    int direct = !pass && resolved[0] && strcmp(resolved, baseUrl);
    strcpy(target, direct ? resolved : baseUrl);
    int stop = !alive(s) || yield_check(x->probe);
    pthread_mutex_unlock(&mu);
    if (stop) return 0;
    memset(&x->reply, 0, sizeof x->reply);
    x->invalid = x->checked = x->paused = x->wasPaused = x->pauseSnap = 0;
    x->invalidWhy = NULL;
    x->pos = x->from; x->at = x->last = mono(); x->firstData = 0;
    strcpy(x->curHopUrl, target);
    int code = net_pipe_run(net, target, headers, on_header, on_data, x, effective, sizeof effective);
    VcReply *r = &x->reply;
    if (x->pauseSnap) return 1;
    if (x->pivot || x->interrupted) return 0;
    /* Server closed a paused connection after verified progress: return 1 so
       produce() seamlessly reconnects at x->pos on the same verified URL. */
    if (x->wasPaused && x->checked && x->pos > x->from && !x->invalid &&
        !expired(r->code) && r->code != 200 && r->code != 416 && !r->noStore) return 1;
    int redirected = effective[0] && strcmp(effective, target);
    if (!pass && !x->helper && !(x->probe && x->probe->deadline) && x->pos == x->from &&
        ((direct && (!r->code || r->code == 200)) || ((direct || redirected) && expired(r->code)))) {
      /* On a TorBox link with no ETag: a plain socket drop (!r->code, e.g. after
         a paused connection closed) must NOT end the session; return 0 so produce()
         reconnects at the same byte on the same resolved target. */
      if (!x->probe && !s->etag[0]) {
        if (expired(r->code)) return -VC_EXPIRED;
        if (!r->code) return 0;
        return -VC_BYPASS;
      }
      pthread_mutex_lock(&mu);
      if (!strcmp(target, resolved) || !strcmp(effective, resolved)) resolved[0] = 0;
      pthread_mutex_unlock(&mu);
      continue;
    }
    if (expired(r->code)) return -VC_EXPIRED;
    if (x->helper && (r->code == 200 || r->code == 416)) return 0;
    if (x->invalid || r->code == 416 || r->code == 200 || r->noStore) {
      if (!x->helper)
        note_changed(s, r->noStore ? "no_store" : x->invalidWhy ? x->invalidWhy :
                        r->code == 416 ? "http_416" : r->code == 200 ? "http_200" : "invalid");
      return -VC_CHANGED;
    }
    if (code != 206 || !x->checked || x->pos != r->end) return 0;
    if (!x->helper && effective[0] && vc_eligible(effective, NULL)) {
      pthread_mutex_lock(&mu); strcpy(resolved, effective); pthread_mutex_unlock(&mu);
    }
    return 1;
  }
  return 0;
}

static void *read_ahead(void *arg) {
  Session *s = arg;
  Assist *a = &s->assist;
  Transfer x = {.s=s, .helper=1, .change=a->change, .from=a->from,
                .end=a->from + ASSIST_BYTES, .out=a->data};
  if (!a->net) a->net = net_pipe_new();
  int rc = a->net ? fetch(a->net, &x) : 0;
  pthread_mutex_lock(&mu);
  if (rc == -VC_CHANGED && !a->cancel && a->change == s->change) fail_locked(s, VC_CHANGED);
  a->result = rc; a->busy = 0;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
  release(s);
  return NULL;
}
static int plan_read(Session *s, long long gap, long long *end, int hinted) {
  Assist *a = &s->assist;
  if (!s->usbActive || s->size < 512 * MIB || !s->async || s->info.window.capacity < 128 * MIB ||
      *end - gap < LEAD_BYTES + ASSIST_BYTES || !vc_torbox(s->direct) ||
      a->busy || s->tailBusy || s->info.rechecking || mono() < a->retry) return 0;
  if (!a->solo) {
    if (!hinted) *end = gap + RATE_SAMPLE;
    return 0;
  }
  if (a->solo >= 80) return 0;
  if (!a->data) a->data = malloc(ASSIST_BYTES);
  if (!a->data) { a->retry = mono() + 60; return 0; }
  a->from = gap + LEAD_BYTES; a->change = s->change;
  a->received = a->cancel = a->result = 0;
  a->busy = 1; s->refs++;
  if (!spawn(read_ahead, s)) {
    a->busy = 0; s->refs--; a->retry = mono() + 60; return 0;
  }
  *end = a->from;
  return 1;
}
static int finish_read(Session *s, Transfer *x, int paired, int rc) {
  Assist *a = &s->assist;
  pthread_mutex_lock(&mu);
  int current = rc == 1 && alive(s) && !G.background && x->change == s->change;
  int extra = 0;
  if (paired) {
    if (current && a->from == x->pos && (a->busy || a->result == 1)) extra = a->received;
    a->cancel = 1;
  }
  double elapsed = mono() - x->at;
  if (current && elapsed > 0 && x->pos - x->from >= RATE_SAMPLE && !x->wasPaused) {
    double bodyTime = x->firstData > 0 && x->last > x->firstData ? x->last - x->firstData : elapsed;
    double bodyRate = (x->pos - x->from + extra) * 8e-6 / fmax(.001, bodyTime);
    if (!paired) a->solo = bodyRate;
    else if (extra < ASSIST_BYTES / 2 || bodyRate < a->solo * 1.10) {
      a->retry = mono() + 60;
      a->solo = 0;
    }
  }
  pthread_mutex_unlock(&mu);
  for (int i = 0; i < extra; ) {
    pthread_mutex_lock(&mu);
    int cancel = s->change != x->change || !alive(s) || G.background;
    pthread_mutex_unlock(&mu);
    if (cancel) { x->pivot = 1; return 0; }
    int n = extra - i > VCS_BLOCK ? VCS_BLOCK : extra - i;
    if (!append(s, a->data + i, (size_t)n)) return 0;
    x->pos += n; i += n;
  }
  return rc;
}

static int probe(Check *p, Transfer *x, long long at, long long end, unsigned char *buf) {
  int r = 0;
  for (int i = 0; i < 2 && !r; i++) {
    *x = (Transfer){.s=p->s, .probe=p, .from=at, .end=end, .out=buf};
    r = fetch(p->net, x);
    if (p->deadline || x->reply.code == 429 || x->reply.code >= 500) break;
  }
  return r;
}
/* Read from internal TV resume store FIRST, then USB store if present. */
static int disk_read(Session *s, long long pos, unsigned char *p, int n) {
  int got = 0;
  if (s->resumeActive) got = vcs_s_read(G.resumeStore, s->serial, pos, p, n);
  if (!got && s->usbActive) {
    got = vcs_s_read(G.usbStore, s->serial, pos, p, n);
    if (!got && vcs_s_blocked(G.usbStore)) {
      pthread_mutex_lock(&mu);
      s->usbLost = 1;
      fail_locked(s, VC_USB_LOST);
      pthread_mutex_unlock(&mu);
    }
  }
  return got;
}
static long long disk_gap(Session *s, long long from, long long *end) {
  long long rEnd = s->size, uEnd = s->size;
  long long rg = s->resumeActive ? vcs_s_gap(G.resumeStore, s->serial, from, &rEnd) : from;
  long long ug = s->usbActive ? vcs_s_gap(G.usbStore, s->serial, from, &uEnd) : from;
  if (rg > from || ug > from) {
    /* Advance across alternating coverage between resumeStore and usbStore. */
    long long pos = rg > ug ? rg : ug;
    for (;;) {
      long long re2 = s->size, ue2 = s->size;
      long long rg2 = s->resumeActive ? vcs_s_gap(G.resumeStore, s->serial, pos, &re2) : pos;
      long long ug2 = s->usbActive ? vcs_s_gap(G.usbStore, s->serial, pos, &ue2) : pos;
      long long next = rg2 > ug2 ? rg2 : ug2;
      if (next == pos) {
        *end = re2 < ue2 ? re2 : ue2;
        return pos;
      }
      pos = next;
    }
  }
  *end = rEnd < uEnd ? rEnd : uEnd;
  return from;
}
static void publish(Session *s, const VcsFile *f, int restored) {
  long long end = f->size, ahead = 0;
  if (restored && f->positionMs > 0 && f->bookmark >= 0 && f->bookmark < f->size)
    ahead = disk_gap(s, f->bookmark, &end) - f->bookmark;
  pthread_mutex_lock(&mu);
  s->size = f->size;
  if (f->format) s->format = f->format;
  if (restored && s->resume > 0 && f->positionMs > 0 && fabs(f->positionMs / 1000.0 - s->resume) < 10) {
    s->cursor = s->mark = f->bookmark; s->ms = f->positionMs;
  }
  long long need = f->bookmark >= 0 && f->size > f->bookmark && f->size - f->bookmark < 8 * MIB
                     ? f->size - f->bookmark : 8 * MIB;
  s->lastSnapMs = restored && f->positionMs > 0 && ahead >= need && ahead > 0 ? f->positionMs : -1;
  s->info.restored = restored; s->info.ready = 1;
  s->info.readyMs = (float)((mono() - s->begin) * 1000);
  s->info.bookmarkMs = restored ? f->positionMs : 0;
  s->info.retainedAhead = ahead;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
}
static int check_bookmark(Check *check, VcsFile *f, const char *modified, int provider) {
  if (f->bookmark < SAMPLE || f->bookmark >= f->size - SAMPLE) return check->deadline ? -VC_BYPASS : 1;
  unsigned char *p = malloc(2 * SAMPLE);
  if (!p) return -VC_BYPASS;
  int n = disk_read(check->s, f->bookmark, p, SAMPLE);
  int r = check->deadline ? -VC_BYPASS : 1;
  if (n) {
    Transfer t;
    r = probe(check, &t, f->bookmark, f->bookmark + n, p + SAMPLE);
    if (r == 1 && (t.reply.total != f->size || t.reply.etag[0] ||
                   strcmp(t.reply.modified, modified) || memcmp(p, p + SAMPLE, (size_t)n))) {
      note_changed(check->s, t.reply.total != f->size ? "bm_size" : t.reply.etag[0] ? "bm_etag" :
                             strcmp(t.reply.modified, modified) ? "bm_modified" : "bm_bytes");
      r = -VC_CHANGED;
    }
    combine_freshness(f, &t.reply, provider);
  }
  free(p);
  return r ? r : -VC_BYPASS;
}
static int identify(Check *check, unsigned char *head, Transfer *opening, VcsFile *file) {
  Session *s = check->s;
  VcsFile f = {0};
  Transfer x;
  int r = probe(check, &x, 0, SAMPLE, head);
  if (r != 1) return r ? r : -VC_BYPASS;
  if (x.pos < 8 || !memcmp(head, "#EXTM3U", 7)) { note_changed(s, "head_m3u"); return -VC_CHANGED; }
  f.scope = s->scope; f.request = s->request; f.size = x.reply.total;
  f.format = x.reply.format ? x.reply.format : s->format;
  if (!f.format && x.pos >= 12 && !memcmp(head + 4, "ftyp", 4)) f.format = VC_MP4;
  if (!f.format && !memcmp(head, "\x1a\x45\xdf\xa3", 4)) f.format = VC_MKV;
  f.prefix = digest(head, (size_t)x.pos);
  f.checked = time(NULL);
  int provider = s->provider || vc_torbox(check->direct);
  combine_freshness(&f, &x.reply, provider);
  if (s->persist && x.reply.etag[0]) {
    f.kind = STRONG;
    f.validator = digest(x.reply.etag, strlen(x.reply.etag));
  } else if (s->persist && provider && f.size > 2 * SAMPLE) {
    unsigned char *tail = malloc(SAMPLE);
    if (!tail) return -VC_BYPASS;
    Transfer t; r = probe(check, &t, f.size - SAMPLE, f.size, tail);
    if (r != 1 || t.reply.total != f.size || strcmp(t.reply.modified, x.reply.modified) || t.reply.etag[0]) {
      free(tail); return r < 0 ? r : -VC_BYPASS;
    }
    SHA256_CTX h; sha256_init(&h); sha256_update(&h, tail, SAMPLE);
    sha256_update(&h, (const unsigned char *)x.reply.modified, strlen(x.reply.modified));
    sha256_final(&h, f.validator.b); f.kind = TORBOX; free(tail);
    combine_freshness(&f, &t.reply, provider);
  }
  if (!f.kind) f.freshUntil = 0;
  *opening = x; *file = f;
  return 1;
}
static int matches(const VcsFile *a, const VcsFile *b) {
  return a->kind && a->kind == b->kind && a->size == b->size &&
         equal(&a->validator, &b->validator) && equal(&a->prefix, &b->prefix);
}
typedef struct {
  Check check;
  Transfer x;
  char direct[DIRECT_MAX];
  long long at, end;
  unsigned char *buf;
  int rc;
  double ms;
} BmProbe;
static void *bm_probe_run(void *arg) {
  BmProbe *b = arg;
  double t0 = mono();
  b->rc = probe(&b->check, &b->x, b->at, b->end, b->buf);
  b->ms = (mono() - t0) * 1000.0;
  return NULL;
}
typedef struct {
  Session *s;
  NetPipe *net;
  ProbeState *ps;
  char direct[DIRECT_MAX];
  char etag[256];
  char modified[96];
  long long size, checked, headUntil;
  int headRevalidate, provider, started, isStrong;
  pthread_t thread;
  double ms;
} TailBg;
static void *tail_bg_run(void *arg) {
  TailBg *tb = arg;
  Session *s = tb->s;
  double t0 = mono();
  unsigned char *tail = NULL;
  int r = -VC_BYPASS, usedEarly = 0, earlyLen = 0;
  long long earlyStart = 0;
  VcReply etReply;
  memset(&etReply, 0, sizeof etReply);
  /* Wait for any in-flight early tail download and validate against head identity. */
  unsigned char *etFree = NULL;
  pthread_mutex_lock(&mu);
  while (s->et.started && s->et.state == 1 && alive(s) && !G.background && mono() - t0 < PROBE_TIME)
    wait_ms(40);
  if (s->et.state == 2 && s->et.buf) {
    int idOk = s->et.total == tb->size && !s->et.noStore &&
               s->et.start >= 0 && s->et.len > 0 && s->et.start + s->et.len == tb->size &&
               (tb->isStrong ? (tb->etag[0] && !strcmp(s->et.etag, tb->etag))
                             : (!s->et.etag[0] && !strcmp(s->et.modified, tb->modified) &&
                                s->et.len >= SAMPLE));
    if (idOk) {
      s->et.state = 3; /* verified against head! */
      usedEarly = 1;
      earlyStart = s->et.start;
      earlyLen = s->et.len;
      etReply = s->et.reply;
      pthread_cond_broadcast(&cv);
    } else {
      et_drop_locked(s, &etFree);
    }
  } else if (s->et.started && s->et.state != 3) {
    et_drop_locked(s, &etFree);
  }
  pthread_mutex_unlock(&mu);
  free(etFree); etFree = NULL;

  if (usedEarly) {
    if (tb->isStrong) {
      int rev = 0, prov = tb->provider;
      long long nowSec = (long long)time(NULL);
      long long fresh = vc_fresh_seconds(&etReply, prov, nowSec, &rev);
      long long cap = prov ? VC_TORBOX_FRESH_MAX : VC_OTHER_FRESH_MAX;
      if (rev || (fresh > 0 && fresh < cap)) {
        long long until = fresh > 0 && fresh < cap ? nowSec + fresh : 0;
        if (s->resumeActive) vcs_s_restrict(G.resumeStore, s->serial, until, rev);
        if (s->usbActive) vcs_s_restrict(G.usbStore, s->serial, until, rev);
      }
      int needRes = s->resumeActive && !vcs_s_has_range(G.resumeStore, s->serial, earlyStart, earlyLen);
      int needUsb = s->usbActive;
      if (needRes || needUsb) {
        unsigned char *cp = malloc((size_t)earlyLen);
        if (cp) {
          int copied = 0;
          pthread_mutex_lock(&mu);
          if (s->et.buf && s->et.state == 3 && s->et.len == earlyLen) {
            memcpy(cp, s->et.buf, (size_t)earlyLen);
            copied = 1;
          }
          pthread_mutex_unlock(&mu);
          if (copied) {
            if (needRes) vcs_s_put(G.resumeStore, s->serial, earlyStart, cp, earlyLen, 1);
            if (needUsb) vcs_s_put(G.usbStore, s->serial, earlyStart, cp, earlyLen, 1);
          }
          free(cp);
        }
      }
      pthread_mutex_lock(&mu);
      if ((s->resumeActive || s->usbActive) && s->et.state == 3) {
        etFree = s->et.buf; s->et.buf = NULL; s->et.len = 0; s->et.cap = 0; s->et.state = 4;
      }
      s->tailBusy = 0; s->written++; pthread_cond_broadcast(&cv);
      pthread_mutex_unlock(&mu);
      free(etFree);
      return NULL;
    }
    tail = malloc((size_t)earlyLen);
    if (tail) {
      int copied = 0;
      pthread_mutex_lock(&mu);
      if (s->et.buf && s->et.state == 3 && s->et.len == earlyLen) {
        memcpy(tail, s->et.buf, (size_t)earlyLen);
        copied = 1;
      }
      pthread_mutex_unlock(&mu);
      if (copied) {
        r = 1;
        tb->ms = (mono() - t0) * 1000.0;
      } else {
        free(tail); tail = NULL; usedEarly = 0;
      }
    } else {
      usedEarly = 0;
    }
  }
  if (!usedEarly && tb->isStrong) {
    pthread_mutex_lock(&mu);
    if (s->et.started && s->et.state != 3 && s->et.state != 4) et_drop_locked(s, &etFree);
    s->tailBusy = 0; pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    free(etFree);
    return NULL;
  }
  Transfer t;
  memset(&t, 0, sizeof t);
  if (!usedEarly) {
    tail = malloc(SAMPLE);
    if (tail && tb->net) {
      Check check = {.s=s, .net=tb->net, .direct=tb->direct};
      r = probe(&check, &t, tb->size - SAMPLE, tb->size, tail);
      tb->ms = (mono() - t0) * 1000.0;
      if (r == 1 && (t.reply.total != tb->size || strcmp(t.reply.modified, tb->modified) || t.reply.etag[0])) {
        note_changed(s, t.reply.total != tb->size ? "tail_bg_size" :
                        t.reply.etag[0] ? "tail_bg_etag" : "tail_bg_modified");
        r = -VC_CHANGED;
      }
    }
  }
  if (r == 1) {
    if (!usedEarly && tb->ps) { extract_host(tb->direct, tb->ps->host); tb->ps->at = mono(); }
    VcsFile tmp = {0};
    tmp.checked = tb->checked;
    tmp.freshUntil = tb->headUntil;
    tmp.revalidate = tb->headRevalidate;
    combine_freshness(&tmp, usedEarly ? &etReply : &t.reply, tb->provider);
    VcsHash val;
    const unsigned char *hashSrc = usedEarly ? tail + (earlyLen - SAMPLE) : tail;
    SHA256_CTX h; sha256_init(&h); sha256_update(&h, hashSrc, SAMPLE);
    sha256_update(&h, (const unsigned char *)tb->modified, strlen(tb->modified));
    sha256_final(&h, val.b);
    if (s->resumeActive) vcs_s_seal_validator(G.resumeStore, s->serial, TORBOX, &val, tb->checked, tmp.freshUntil, tmp.revalidate);
    if (s->usbActive) vcs_s_seal_validator(G.usbStore, s->serial, TORBOX, &val, tb->checked, tmp.freshUntil, tmp.revalidate);
    pthread_mutex_lock(&mu);
    if (!tmp.revalidate && tmp.freshUntil == tb->checked + VC_TORBOX_FRESH_MAX && alive(s))
      s->recheckAt = tb->checked + RECHECK_AFTER;
    pthread_mutex_unlock(&mu);
    long long svStart = usedEarly ? earlyStart : tb->size - SAMPLE;
    int svLen = usedEarly ? earlyLen : SAMPLE;
    if (s->resumeActive && !vcs_s_has_range(G.resumeStore, s->serial, svStart, svLen))
      vcs_s_put(G.resumeStore, s->serial, svStart, tail, svLen, 1);
    if (s->usbActive)
      vcs_s_put(G.usbStore, s->serial, svStart, tail, svLen, 1);
    pthread_mutex_lock(&mu);
    if (usedEarly && (s->resumeActive || s->usbActive) && s->et.state == 3) {
      etFree = s->et.buf; s->et.buf = NULL; s->et.len = 0; s->et.cap = 0; s->et.state = 4;
    }
    s->tailBusy = 0;
    s->written++;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    free(etFree);
    snapshot(s);
  } else {
    pthread_mutex_lock(&mu);
    if ((r == -VC_CHANGED || r == -VC_EXPIRED) && alive(s) && s->renewState == VC_RENEW_NONE)
      fail_locked(s, -r);
    s->tailBusy = 0;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
  }
  free(tail);
  return NULL;
}

static int local(Session *s, long long pos, unsigned char *p, int n);
static int local_full(Session *s, long long pos, unsigned char *p, int want) {
  int got = 0;
  while (got < want) {
    int n = local(s, pos + got, p + got, want - got);
    if (n <= 0) break;
    got += n;
  }
  return got;
}
static int lanes_busy_locked(const Session *s) {
  for (int i = 0; i < LANES; i++) if (s->lane[i].busy) return 1;
  return 0;
}
/* In-session background link renewal for expired TorBox links. Keeps saved data
   playing while sb_renew_stream() runs on the main thread, with s->verified = 0
   so zero unchecked network bytes can ever be served or spliced. Accepts the
   renewed URL ONLY if filename (checked in vcache_renew_supply), size, head,
   tail and bookmark checks ALL match. */
static int renew_and_verify(Session *s, NetPipe *net, const VcsFile *old, int inPrepare) {
  if (!old || !old->kind || old->size <= 0) return -VC_EXPIRED;
  pthread_mutex_lock(&mu);
  int allowed = G.bgRenewEnabled && s->persist && (s->provider || old->kind == TORBOX) &&
                s->filename[0] && alive(s) && s->renewAttempts < 2 &&
                (s->lastRenewAt <= 0 || mono() - s->lastRenewAt >= 60.0);
  if (!allowed) { pthread_mutex_unlock(&mu); return -VC_EXPIRED; }
  s->renewAttempts++;
  s->verified = 0;
  s->assist.cancel = 1;
  s->change++;
  s->renewState = VC_RENEW_NEEDED;
  s->info.renewing = 1;
  pthread_cond_broadcast(&cv);

  double waitStart = mono();
  while (alive(s) && s->renewState == VC_RENEW_NEEDED && mono() - waitStart < RENEW_WAIT_S)
    wait_ms(100);
  if (!alive(s)) {
    s->renewState = VC_RENEW_NONE; s->info.renewing = 0;
    pthread_mutex_unlock(&mu);
    return -VC_BYPASS;
  }
  if (s->renewState != VC_RENEW_READY) {
    s->renewState = VC_RENEW_NONE; s->info.renewing = 0;
    pthread_mutex_unlock(&mu);
    return -VC_EXPIRED;
  }
  char newUrl[SB_URL_MAX];
  VcsHash newReq = s->renewRequest;
  strcpy(newUrl, s->renewUrl);
  long long curMark = s->mark >= 0 ? s->mark : old->bookmark;
  long long retainedAhead = s->info.retainedAhead;
  double drainStart = mono();
  while (alive(s) && (s->assist.busy || lanes_busy_locked(s) || s->info.rechecking || s->tailBusy) &&
         mono() - drainStart < 2.0)
    wait_ms(50);
  if (!alive(s) || s->assist.busy || lanes_busy_locked(s) || s->info.rechecking || s->tailBusy) {
    s->renewState = VC_RENEW_NONE; s->info.renewing = 0;
    pthread_mutex_unlock(&mu);
    return -VC_EXPIRED;
  }
  pthread_mutex_unlock(&mu);

  unsigned char *headBuf = malloc(SAMPLE);
  unsigned char *tailBuf = malloc(SAMPLE);
  unsigned char *localTail = malloc(SAMPLE);
  unsigned char *bmBuf = malloc(2 * SAMPLE);
  int ret = -VC_EXPIRED;
  if (!headBuf || !tailBuf || !localTail || !bmBuf) { ret = -VC_BYPASS; goto out; }

  char newDirect[DIRECT_MAX] = "";
  Check check = {.s = s, .net = net, .direct = newDirect, .urlOverride = newUrl};

  /* 1. Head check (0..SAMPLE) + total size check */
  Transfer hx;
  int r = probe(&check, &hx, 0, SAMPLE, headBuf);
  if (r != 1) { ret = r == -VC_CHANGED ? -VC_CHANGED : -VC_EXPIRED; goto out; }
  if (hx.pos < 8 || !memcmp(headBuf, "#EXTM3U", 7)) { note_changed(s, "renew_head_m3u"); ret = -VC_CHANGED; goto out; }
  if (hx.reply.total != old->size) { note_changed(s, "renew_size"); ret = -VC_CHANGED; goto out; }
  VcsHash newPrefix = digest(headBuf, (size_t)hx.pos);
  if (!equal(&newPrefix, &old->prefix)) { note_changed(s, "renew_prefix"); ret = -VC_CHANGED; goto out; }

  VcsFile f = {0};
  f.scope = s->scope; f.request = newReq; f.size = hx.reply.total;
  f.format = hx.reply.format ? hx.reply.format : (old->format ? old->format : s->format);
  f.prefix = newPrefix; f.checked = time(NULL);
  int provider = s->provider || vc_torbox(newUrl) || vc_torbox(newDirect);
  combine_freshness(&f, &hx.reply, provider);

  /* 2. Tail check ([size - SAMPLE, size)) */
  long long tailAt = old->size > SAMPLE ? old->size - SAMPLE : 0;
  int tailWant = (int)(old->size - tailAt);
  Transfer tx;
  r = probe(&check, &tx, tailAt, old->size, tailBuf);
  if (r != 1) { ret = r == -VC_CHANGED ? -VC_CHANGED : -VC_EXPIRED; goto out; }
  if (tx.reply.total != old->size || (tx.pos - tx.from) != tailWant) { note_changed(s, "renew_tail_size"); ret = -VC_CHANGED; goto out; }
  int validatorChanged = 0;
  if (hx.reply.etag[0]) {
    if (strcmp(tx.reply.etag, hx.reply.etag) != 0) { note_changed(s, "renew_etag"); ret = -VC_CHANGED; goto out; }
    f.kind = STRONG;
    f.validator = digest(hx.reply.etag, strlen(hx.reply.etag));
  } else if (provider && tailWant == SAMPLE) {
    if (tx.reply.etag[0] || strcmp(tx.reply.modified, hx.reply.modified) != 0) {
      note_changed(s, "renew_tb_headers"); ret = -VC_CHANGED; goto out;
    }
    SHA256_CTX h; sha256_init(&h); sha256_update(&h, tailBuf, SAMPLE);
    sha256_update(&h, (const unsigned char *)hx.reply.modified, strlen(hx.reply.modified));
    sha256_final(&h, f.validator.b);
    f.kind = TORBOX;
  } else {
    note_changed(s, "renew_kind"); ret = -VC_CHANGED; goto out;
  }
  validatorChanged = !matches(&f, old);
  if (validatorChanged && !provider) {
    note_changed(s, old->kind == STRONG ? "renew_etag_changed" : "renew_validator_changed");
    ret = -VC_CHANGED; goto out;
  }
  int localTailLen = local_full(s, tailAt, localTail, tailWant);
  if (validatorChanged && localTailLen != tailWant) {
    note_changed(s, "renew_tail_missing"); ret = -VC_CHANGED; goto out;
  }
  if (localTailLen > 0 && memcmp(localTail, tailBuf, (size_t)localTailLen) != 0) {
    note_changed(s, "renew_tail_bytes"); ret = -VC_CHANGED; goto out;
  }
  combine_freshness(&f, &tx.reply, provider);

  /* 3. Bookmark check (64 KiB at bookmark or current playhead) */
  long long bmOffsets[2] = { inPrepare ? old->bookmark : curMark, old->bookmark };
  int bmChecked = 0;
  for (int bi = 0; bi < 2 && !bmChecked; bi++) {
    long long bmAt = bmOffsets[bi];
    if (bmAt < SAMPLE || bmAt >= old->size - SAMPLE) continue;
    int bmLen = local_full(s, bmAt, bmBuf, SAMPLE);
    if (bmLen <= 0) continue;
    Transfer bx;
    r = probe(&check, &bx, bmAt, bmAt + bmLen, bmBuf + SAMPLE);
    if (r != 1) { ret = r == -VC_CHANGED ? -VC_CHANGED : -VC_EXPIRED; goto out; }
    if (bx.reply.total != old->size || (bx.pos - bx.from) != bmLen) { note_changed(s, "renew_bm_size"); ret = -VC_CHANGED; goto out; }
    if (hx.reply.etag[0]) {
      if (strcmp(bx.reply.etag, hx.reply.etag) != 0) { note_changed(s, "renew_bm_etag"); ret = -VC_CHANGED; goto out; }
    } else {
      if (bx.reply.etag[0] || strcmp(bx.reply.modified, hx.reply.modified) != 0) { note_changed(s, "renew_bm_modified"); ret = -VC_CHANGED; goto out; }
    }
    if (memcmp(bmBuf, bmBuf + SAMPLE, (size_t)bmLen) != 0) { note_changed(s, "renew_bm_bytes"); ret = -VC_CHANGED; goto out; }
    combine_freshness(&f, &bx.reply, provider);
    bmChecked = 1;
  }
  /* When inPrepare && retainedAhead > 0, bookmark bytes exist on disk and MUST match.
     If no local bytes exist at bookmark (e.g. cold head/tail only, or evicted mid-watch
     window), filename + size + head + tail already verify every retained byte. */
  if (inPrepare && retainedAhead > 0 && old->bookmark >= SAMPLE && old->bookmark < old->size - SAMPLE && !bmChecked) {
    note_changed(s, "renew_bm_missing"); ret = -VC_CHANGED; goto out;
  }

  /* All checks passed (filename, size, head, tail, bookmark): commit durably before exposing. */
  int rUpd = 1, uUpd = 1;
  if (s->resumeActive) {
    rUpd = vcs_s_update_request(G.resumeStore, s->serial, &newReq);
    if (rUpd) {
      if (validatorChanged)
        vcs_s_update_validator(G.resumeStore, s->serial, f.kind, &f.validator, f.checked, f.freshUntil, f.revalidate);
      else
        vcs_s_freshness(G.resumeStore, s->serial, f.checked, f.freshUntil, f.revalidate);
      if (!vcs_s_has_range(G.resumeStore, s->serial, tailAt, tailWant))
        (void)vcs_s_put(G.resumeStore, s->serial, tailAt, tailBuf, tailWant, 1);
      if (!vcs_s_flush_index(G.resumeStore, s->serial)) rUpd = 0;
    }
  }
  if (s->usbActive) {
    uUpd = vcs_s_update_request(G.usbStore, s->serial, &newReq);
    if (uUpd) {
      if (validatorChanged)
        vcs_s_update_validator(G.usbStore, s->serial, f.kind, &f.validator, f.checked, f.freshUntil, f.revalidate);
      else
        vcs_s_freshness(G.usbStore, s->serial, f.checked, f.freshUntil, f.revalidate);
      if (!vcs_s_has_range(G.usbStore, s->serial, tailAt, tailWant) &&
          !vcs_s_put(G.usbStore, s->serial, tailAt, tailBuf, tailWant, 1)) {
        uUpd = 0;
      }
    }
    if (!uUpd) {
      pthread_mutex_lock(&mu);
      s->usbLost = 1;
      pthread_mutex_unlock(&mu);
      ret = -VC_USB_LOST;
      goto out;
    }
  }
  if (s->resumeActive && !rUpd && !s->usbActive) {
    ret = -VC_BYPASS;
    goto out;
  }
  pthread_mutex_lock(&mu);
  strcpy(s->url, newUrl);
  s->request = newReq;
  strcpy(s->direct, newDirect);
  strcpy(s->etag, hx.reply.etag);
  strcpy(s->modified, hx.reply.modified);
  if (inPrepare) {
    memcpy(s->temp, headBuf, (size_t)hx.pos);
    s->tempStart = 0; s->tempLen = (int)hx.pos; s->next = hx.pos;
  }
  if (!f.revalidate && f.freshUntil == f.checked + VC_TORBOX_FRESH_MAX && provider)
    s->recheckAt = f.checked + RECHECK_AFTER;
  else
    s->recheckAt = 0;
  s->renewState = VC_RENEW_NONE;
  s->info.renewing = 0;
  s->info.renewGen++;
  s->lastRenewAt = mono();
  s->verified = 1;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
  snapshot(s);
  fprintf(stderr, "[vcache] background link renewal verified (filename+size+head+tail+bookmark ok, seamless)\n");
  ret = 1;

out:
  free(headBuf); free(tailBuf); free(localTail); free(bmBuf);
  if (ret != 1) {
    pthread_mutex_lock(&mu);
    s->renewState = VC_RENEW_NONE;
    s->info.renewing = 0;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
  }
  return ret;
}

static int begin_stores(Session *s, const VcsFile *file, int rReuse, int uReuse) {
  if (s->useResume) s->resumeActive = vcs_s_begin(G.resumeStore, s->serial, file, rReuse);
  if (s->useUsb) s->usbActive = vcs_s_begin(G.usbStore, s->serial, file, uReuse);
  pthread_mutex_lock(&mu);
  s->info.ramOnly = !s->usbActive;
  pthread_mutex_unlock(&mu);
  return s->resumeActive || s->usbActive;
}

static int prepare(Session *s, NetPipe *net, NetPipe *probeNet, ProbeState *ps, TailBg **outTailBg) {
  *outTailBg = NULL;
  VcsFile rOld = {0}, uOld = {0}, old = {0}, f = {0};
  /* Lookup internal TV resume store FIRST, then USB store if present. */
  int rHit = s->useResume ? vcs_s_lookup(G.resumeStore, &s->scope, &s->request, &rOld) : -1;
  int uHit = s->useUsb ? vcs_s_lookup(G.usbStore, &s->scope, &s->request, &uOld) : -1;
  if (rHit < 0) s->useResume = 0;
  if (uHit < 0) s->useUsb = 0;
  if (!s->useResume && !s->useUsb) return -VC_BYPASS;

  int hit = 0;
  if (rHit == 2 && uHit == 2 && matches(&rOld, &uOld)) {
    hit = 2;
    old = uOld.used > rOld.used ? uOld : rOld;
  } else if (rHit == 2) { hit = 2; old = rOld; }
  else if (uHit == 2) { hit = 2; old = uOld; }
  else if (rHit == 1) { hit = 1; old = rOld; }
  else if (uHit == 1) { hit = 1; old = uOld; }

  int64_t now = time(NULL);
  int fast = hit == 2 && s->persist && s->resume > 0 && old.checked <= now &&
             old.freshUntil > now && !old.revalidate;
  if (fast) {
    int rReuse = rHit == 2 && matches(&rOld, &old);
    int uReuse = uHit == 2 && matches(&uOld, &old);
    if (!begin_stores(s, &old, rReuse, uReuse)) return -VC_BYPASS;
    publish(s, &old, 1);
    snapshot(s);
  }
  Check check = {.s=s, .net=net, .direct=s->direct};
  Transfer x;
  double tHead0 = mono();
  int r = 0;
  for (int i = 0; i < 2 && !r; i++) {
    x = (Transfer){.s=s, .probe=&check, .from=0, .end=SAMPLE, .out=s->temp,
                   .openingHead=(!fast && s->persist && !hit)};
    r = fetch(net, &x);
    if (check.deadline || x.reply.code == 429 || x.reply.code >= 500) break;
  }
  double headMs = (mono() - tHead0) * 1000.0;
  if (r != 1) {
    if (fast && r == -VC_EXPIRED) return renew_and_verify(s, net, &old, 1);
    return r ? r : -VC_BYPASS;
  }
  if (x.pos < 8 || !memcmp(s->temp, "#EXTM3U", 7)) { note_changed(s, "head_m3u"); return -VC_CHANGED; }
  double headConnMs = 0, headTlsMs = 0, headTtfbMs = 0; long headNew = 0;
  net_pipe_timing(net, &headConnMs, &headTlsMs, &headTtfbMs, &headNew);
  if (ps && headNew > 0 && headTlsMs > 0) ps->lastTlsMs = headTlsMs;
  f.scope = s->scope; f.request = s->request; f.size = x.reply.total;
  f.format = x.reply.format ? x.reply.format : s->format;
  if (!f.format && x.pos >= 12 && !memcmp(s->temp + 4, "ftyp", 4)) f.format = VC_MP4;
  if (!f.format && !memcmp(s->temp, "\x1a\x45\xdf\xa3", 4)) f.format = VC_MKV;
  f.prefix = digest(s->temp, (size_t)x.pos);
  f.checked = time(NULL);
  int provider = s->provider || vc_torbox(s->direct);
  combine_freshness(&f, &x.reply, provider);

  unsigned char *tail = NULL, *bmLocal = NULL;
  BmProbe *bm = NULL;
  int bmStarted = 0, bmLen = 0, ret = 1;
  double tailMs = 0, bmMs = 0;
  const char *modeTag = "plain";

  if (s->persist && x.reply.etag[0]) {
    f.kind = STRONG;
    f.validator = digest(x.reply.etag, strlen(x.reply.etag));
    modeTag = "strong";
  } else if (s->persist && provider && f.size > 2 * SAMPLE) {
    int candidate = hit == 2 && old.kind > 0 && old.size == f.size && equal(&f.prefix, &old.prefix);
    if (!candidate && !fast) {
      long long headUntil = f.freshUntil; int headRev = f.revalidate;
      f.kind = 0; f.freshUntil = 0;
      if (!begin_stores(s, &f, 0, 0)) return -VC_BYPASS;
      publish(s, &f, 0);
      TailBg *tb = probeNet ? calloc(1, sizeof *tb) : NULL;
      pthread_mutex_lock(&mu);
      unsigned char *etDrop = NULL;
      strcpy(s->etag, x.reply.etag); strcpy(s->modified, x.reply.modified);
      s->tempStart = 0; s->tempLen = (int)x.pos; s->next = x.pos;
      s->verifiedAt = mono();
      s->verified = 1;
      if (tb) {
        tb->s = s; tb->net = probeNet; tb->ps = ps;
        strcpy(tb->direct, s->direct); strcpy(tb->modified, x.reply.modified);
        tb->size = f.size; tb->checked = f.checked;
        tb->headUntil = headUntil; tb->headRevalidate = headRev; tb->provider = provider;
        s->tailBusy = 1;
      } else if (s->et.started && s->et.state != 3 && s->et.state != 4) {
        et_drop_locked(s, &etDrop);
      }
      pthread_cond_broadcast(&cv);
      pthread_mutex_unlock(&mu);
      free(etDrop);
      if (tb) {
        if (spawn_joinable(&tb->thread, tail_bg_run, tb)) {
          tb->started = 1; *outTailBg = tb;
        } else {
          unsigned char *etDrop2 = NULL;
          pthread_mutex_lock(&mu);
          if (s->et.started && s->et.state != 3 && s->et.state != 4) et_drop_locked(s, &etDrop2);
          s->tailBusy = 0; pthread_cond_broadcast(&cv);
          pthread_mutex_unlock(&mu);
          free(etDrop2);
          free(tb);
        }
      }
      snapshot(s);
      fprintf(stderr, "[vcache] progressive read (%s, cold, torbox-bg-tail, head %.0f ms [tls %.0f, ttfb %.0f, new %ld], ready %.1f ms), %lld MiB available\n",
              s->usbActive ? "usb" : "ram", headMs, headTlsMs, headTtfbMs, headNew, s->info.readyMs, s->info.window.capacity / MIB);
      return 1;
    }
    tail = malloc(SAMPLE);
    if (!tail) { ret = -VC_BYPASS; goto done; }
    if (candidate && old.bookmark >= SAMPLE && old.bookmark < f.size - SAMPLE) {
      if (fast) {
        bmLocal = malloc(SAMPLE);
        if (bmLocal) bmLen = disk_read(s, old.bookmark, bmLocal, SAMPLE);
      } else {
        if (s->useResume) bmLen = vcs_s_block_avail(G.resumeStore, &s->scope, &s->request, old.bookmark, SAMPLE);
        if (!bmLen && s->useUsb) bmLen = vcs_s_block_avail(G.usbStore, &s->scope, &s->request, old.bookmark, SAMPLE);
      }
    }
    double serverTtfbMs = headTtfbMs > headTlsMs ? headTtfbMs - headTlsMs : headTtfbMs;
    int probeWarm = ps && same_url_host(ps->host, s->direct) && ps->at > 0 && mono() - ps->at < 45.0;
    double estTlsMs = !strncmp(s->direct, "https://", 8)
      ? (headNew > 0 && headTlsMs > 0 ? headTlsMs : (ps && ps->lastTlsMs > 0 ? ps->lastTlsMs : 200.0))
      : 0.0;
    int runPar = bmLen > 0 && probeNet && (probeWarm || serverTtfbMs >= estTlsMs);
    pthread_t bmThread;
    if (runPar) {
      bm = calloc(1, sizeof *bm);
      if (bm) bm->buf = malloc(SAMPLE);
      if (bm && bm->buf) {
        pthread_mutex_lock(&mu);
        strcpy(bm->direct, s->direct);
        pthread_mutex_unlock(&mu);
        bm->check = (Check){.s=s, .net=probeNet, .direct=bm->direct};
        bm->at = old.bookmark; bm->end = old.bookmark + bmLen;
        bmStarted = spawn_joinable(&bmThread, bm_probe_run, bm);
      }
    }
    double tTail0 = mono();
    Transfer t; r = probe(&check, &t, f.size - SAMPLE, f.size, tail);
    tailMs = (mono() - tTail0) * 1000.0;
    if (bmStarted) {
      pthread_join(bmThread, NULL);
      bmMs = bm->ms;
      if (bm->rc == 1 && ps) { extract_host(bm->direct, ps->host); ps->at = mono(); }
    }
    if (r != 1 || t.reply.total != f.size || strcmp(t.reply.modified, x.reply.modified) || t.reply.etag[0]) {
      ret = r < 0 ? r : -VC_BYPASS; goto done;
    }
    SHA256_CTX h; sha256_init(&h); sha256_update(&h, tail, SAMPLE);
    sha256_update(&h, (const unsigned char *)x.reply.modified, strlen(x.reply.modified));
    sha256_final(&h, f.validator.b); f.kind = TORBOX;
    combine_freshness(&f, &t.reply, provider);
    modeTag = bmStarted ? "torbox-par" : "torbox-seq";
  } else {
    f.freshUntil = 0;
  }

  int reuse = hit && matches(&f, &old) && (hit == 2 || f.kind == STRONG);
  int validatorChanged = 0, bmVerified = 0;
  if (fast && !reuse) {
    /* TorBox CDN nodes can return a different ETag/Last-Modified (or switch
       between ETag and no-ETag) for the exact same cached file. Rather than
       tearing down playback back to the loading screen, verify 64 KiB tail
       and 64 KiB bookmark bytes against the local store before accepting. */
    int contentOk = 0;
    if (s->persist && provider && f.kind > 0 && old.kind > 0 &&
        f.size == old.size && f.size > 2 * SAMPLE && equal(&f.prefix, &old.prefix)) {
      unsigned char *localTail = malloc(SAMPLE);
      int localTailLen = localTail ? local_full(s, f.size - SAMPLE, localTail, SAMPLE) : 0;
      if (localTail && localTailLen == SAMPLE) {
        int tailOk = 1;
        if (!tail) {
          tail = malloc(SAMPLE);
          if (!tail) { free(localTail); ret = -VC_BYPASS; goto done; }
          double tTail0 = mono();
          Transfer t;
          r = probe(&check, &t, f.size - SAMPLE, f.size, tail);
          tailMs = (mono() - tTail0) * 1000.0;
          if (r != 1) { free(localTail); ret = r < 0 ? r : -VC_BYPASS; goto done; }
          if (t.reply.total != f.size || (t.pos - t.from) != SAMPLE ||
              (x.reply.etag[0] ? strcmp(t.reply.etag, x.reply.etag) != 0
                               : (t.reply.etag[0] || strcmp(t.reply.modified, x.reply.modified) != 0))) {
            tailOk = 0;
          } else {
            combine_freshness(&f, &t.reply, provider);
          }
        }
        if (tailOk && memcmp(localTail, tail, SAMPLE) == 0) {
          int bmOk = 1;
          if (old.bookmark >= SAMPLE && old.bookmark < f.size - SAMPLE) {
            if (!bmLocal) {
              bmLocal = malloc(SAMPLE);
              if (!bmLocal) { free(localTail); ret = -VC_BYPASS; goto done; }
              bmLen = local_full(s, old.bookmark, bmLocal, SAMPLE);
            }
            if (bmLen <= 0) {
              if (s->info.retainedAhead > 0) bmOk = 0;
            } else if (bmStarted && bm && bm->rc == 1 &&
                       bm->at == old.bookmark && bm->end == old.bookmark + bmLen) {
              if (bm->x.reply.total != f.size || (bm->x.pos - bm->x.from) != bmLen ||
                  (x.reply.etag[0] ? strcmp(bm->x.reply.etag, x.reply.etag) != 0
                                   : (bm->x.reply.etag[0] || strcmp(bm->x.reply.modified, x.reply.modified) != 0)) ||
                  memcmp(bmLocal, bm->buf, (size_t)bmLen) != 0) {
                bmOk = 0;
              } else {
                combine_freshness(&f, &bm->x.reply, provider);
              }
            } else if (bmStarted && bm && bm->rc != 1) {
              free(localTail);
              ret = bm->rc < 0 ? bm->rc : -VC_BYPASS; goto done;
            } else {
              unsigned char *netBm = malloc(SAMPLE);
              if (!netBm) { free(localTail); ret = -VC_BYPASS; goto done; }
              double tBm0 = mono();
              Transfer bx;
              r = probe(&check, &bx, old.bookmark, old.bookmark + bmLen, netBm);
              bmMs = (mono() - tBm0) * 1000.0;
              if (r != 1) {
                free(netBm); free(localTail);
                ret = r < 0 ? r : -VC_BYPASS; goto done;
              }
              if (bx.reply.total != f.size || (bx.pos - bx.from) != bmLen ||
                  (x.reply.etag[0] ? strcmp(bx.reply.etag, x.reply.etag) != 0
                                   : (bx.reply.etag[0] || strcmp(bx.reply.modified, x.reply.modified) != 0)) ||
                  memcmp(bmLocal, netBm, (size_t)bmLen) != 0) {
                bmOk = 0;
              } else {
                combine_freshness(&f, &bx.reply, provider);
              }
              free(netBm);
            }
          }
          if (bmOk) contentOk = 1;
        }
      }
      free(localTail);
    }
    if (contentOk) {
      reuse = 1;
      validatorChanged = 1;
      bmVerified = 1;
      modeTag = f.kind == STRONG ? "torbox-reval-strong" : "torbox-reval-tb";
    } else {
      const char *why = !hit ? "no_hit"
        : !f.kind ? "no_validator"
        : f.kind != old.kind ? (old.kind == STRONG ? "kind_strong_to_other" : "kind_other_to_strong")
        : f.size != old.size ? "size"
        : !equal(&f.prefix, &old.prefix) ? "prefix"
        : !equal(&f.validator, &old.validator) ? (f.kind == STRONG ? "etag" : "tail_or_modified")
        : "hit_mode";
      note_changed(s, why);
      ret = -VC_CHANGED; goto done;
    }
  }
  if (reuse) { f.bookmark = old.bookmark; f.positionMs = old.positionMs; }
  if (!fast) {
    VcsFile initial = f;
    if (reuse && f.kind == TORBOX) { initial.freshUntil = 0; initial.revalidate = 1; }
    int rReuse = reuse && rHit > 0 && matches(&f, &rOld) && (rHit == 2 || f.kind == STRONG);
    int uReuse = reuse && uHit > 0 && matches(&f, &uOld) && (uHit == 2 || f.kind == STRONG);
    if (!begin_stores(s, &initial, rReuse, uReuse)) { ret = -VC_BYPASS; goto done; }
  }
  if (reuse && f.kind == TORBOX && !bmVerified) {
    if (bmStarted) {
      int n = bmLen;
      if (!fast) {
        bmLocal = malloc(SAMPLE);
        if (!bmLocal) { ret = -VC_BYPASS; goto done; }
        n = disk_read(s, f.bookmark, bmLocal, SAMPLE);
      }
      if (n == bmLen && n > 0) {
        r = bm->rc;
        if (r == 1 && (bm->x.reply.total != f.size || bm->x.reply.etag[0] ||
                       strcmp(bm->x.reply.modified, x.reply.modified) ||
                       memcmp(bmLocal, bm->buf, (size_t)n))) {
          note_changed(s, bm->x.reply.total != f.size ? "par_bm_size" : bm->x.reply.etag[0] ? "par_bm_etag" :
                          strcmp(bm->x.reply.modified, x.reply.modified) ? "par_bm_modified" : "par_bm_bytes");
          r = -VC_CHANGED;
        }
        combine_freshness(&f, &bm->x.reply, provider);
        if (r != 1) { ret = r ? r : -VC_BYPASS; goto done; }
      } else if (n > 0) {
        double tBm0 = mono();
        r = check_bookmark(&check, &f, x.reply.modified, provider);
        bmMs = (mono() - tBm0) * 1000.0;
        if (r != 1) { ret = r; goto done; }
      }
    } else {
      double tBm0 = mono();
      r = check_bookmark(&check, &f, x.reply.modified, provider);
      bmMs = (mono() - tBm0) * 1000.0;
      if (r != 1) { ret = r; goto done; }
    }
  }
  if (tail) {
    if (s->resumeActive && !vcs_s_has_range(G.resumeStore, s->serial, f.size - SAMPLE, SAMPLE))
      vcs_s_put(G.resumeStore, s->serial, f.size - SAMPLE, tail, SAMPLE, 1);
    if (s->usbActive)
      vcs_s_put(G.usbStore, s->serial, f.size - SAMPLE, tail, SAMPLE, 1);
  }
  if (reuse) {
    if (validatorChanged) {
      if (s->resumeActive) vcs_s_update_validator(G.resumeStore, s->serial, f.kind, &f.validator, f.checked, f.freshUntil, f.revalidate);
      if (s->usbActive) vcs_s_update_validator(G.usbStore, s->serial, f.kind, &f.validator, f.checked, f.freshUntil, f.revalidate);
    } else {
      if (s->resumeActive) vcs_s_freshness(G.resumeStore, s->serial, f.checked, f.freshUntil, f.revalidate);
      if (s->usbActive) vcs_s_freshness(G.usbStore, s->serial, f.checked, f.freshUntil, f.revalidate);
    }
  }
  if (!fast) publish(s, &f, reuse);
  unsigned char *etDropP = NULL;
  pthread_mutex_lock(&mu);
  int startStrongTail = (f.kind == STRONG && s->et.started && !reuse);
  if (!startStrongTail && s->et.started && (s->et.state == 1 || s->et.state == 2))
    et_drop_locked(s, &etDropP);
  if (!f.revalidate && f.freshUntil == f.checked + VC_TORBOX_FRESH_MAX && provider)
    s->recheckAt = f.checked + RECHECK_AFTER;
  strcpy(s->etag, x.reply.etag); strcpy(s->modified, x.reply.modified);
  s->tempStart = 0; s->tempLen = (int)x.pos; s->next = x.pos;
  s->verifiedAt = mono();
  s->verified = 1;
  if (startStrongTail) s->tailBusy = 1;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
  free(etDropP);
  if (startStrongTail) {
    TailBg *tb = calloc(1, sizeof *tb);
    if (tb) {
      tb->s = s; tb->isStrong = 1; tb->size = f.size; tb->checked = f.checked; tb->provider = provider;
      strcpy(tb->etag, x.reply.etag); strcpy(tb->modified, x.reply.modified);
      if (spawn_joinable(&tb->thread, tail_bg_run, tb)) {
        tb->started = 1; *outTailBg = tb;
      } else {
        unsigned char *etDropS = NULL;
        pthread_mutex_lock(&mu);
        et_drop_locked(s, &etDropS);
        s->tailBusy = 0; pthread_cond_broadcast(&cv);
        pthread_mutex_unlock(&mu);
        free(etDropS);
        free(tb);
      }
    } else {
      unsigned char *etDropS = NULL;
      pthread_mutex_lock(&mu);
      et_drop_locked(s, &etDropS);
      s->tailBusy = 0; pthread_cond_broadcast(&cv);
      pthread_mutex_unlock(&mu);
      free(etDropS);
    }
  }
  snapshot(s);
  fprintf(stderr, "[vcache] %s (%s, %s, %s, head %.0f ms [tls %.0f, ttfb %.0f, new %ld], tail %.0f ms, bm %.0f ms, ready %.1f ms, verify %.0f ms), %lld MiB available\n",
          reuse ? "retained file verified" : "progressive read",
          s->usbActive ? "usb" : "ram",
          fast ? "fast" : reuse ? "sync" : "cold", modeTag,
          headMs, headTlsMs, headTtfbMs, headNew, tailMs, bmMs,
          s->info.readyMs, (mono() - s->begin) * 1000.0, s->info.window.capacity / MIB);
done:
  free(tail);
  free(bmLocal);
  if (bm) { free(bm->buf); free(bm); }
  if (fast && ret == -VC_EXPIRED) return renew_and_verify(s, net, &old, 1);
  return ret;
}

static void *recheck_file(void *arg) {
  Session *s = arg;
  char direct[DIRECT_MAX] = "";
  Check check = {.s=s, .direct=direct, .deadline=mono() + 6};
  VcsFile old, file;
  Transfer x;
  pthread_mutex_lock(&mu);
  check.change = s->change;
  long long bookmark = s->mark;
  int run = alive(s) && !yield_check(&check);
  pthread_mutex_unlock(&mu);
  VcsStore *primaryStore = s->resumeActive ? G.resumeStore : s->usbActive ? G.usbStore : NULL;
  if (run && primaryStore && vcs_s_recheck_file(primaryStore, s->serial, &old)) {
    unsigned char *head = malloc(SAMPLE);
    check.net = net_pipe_new();
    int r = head && check.net ? identify(&check, head, &x, &file) : -VC_BYPASS;
    if (r == 1 && !matches(&file, &old)) r = -VC_CHANGED;
    if (r == 1 && file.kind == TORBOX) {
      file.bookmark = bookmark;
      r = check_bookmark(&check, &file, x.reply.modified, 1);
    }
    free(head);
    net_pipe_free(check.net);
    pthread_mutex_lock(&mu);
    int stale = !alive(s) || yield_check(&check) || s->renewState != VC_RENEW_NONE;
    int full = r == 1 && !file.revalidate && file.freshUntil == file.checked + VC_TORBOX_FRESH_MAX;
    int ok = !stale && full && file.checked > old.checked;
    if (ok) s->recheckAt = file.checked + RECHECK_AFTER;
    else if (!stale && r == -VC_BYPASS) s->recheckAt = time(NULL) + RECHECK_AFTER;
    if (!stale && r == -VC_CHANGED) s->discard = 1;
    pthread_mutex_unlock(&mu);
    if (ok) {
      if (s->resumeActive) vcs_s_freshness(G.resumeStore, s->serial, file.checked, file.freshUntil, 0);
      if (s->usbActive) vcs_s_freshness(G.usbStore, s->serial, file.checked, file.freshUntil, 0);
    } else if (!stale && ((r == 1 && !full) || r == -VC_CHANGED || r == -VC_EXPIRED)) {
      if (s->resumeActive) vcs_s_restrict(G.resumeStore, s->serial, 0, 1);
      if (s->usbActive) vcs_s_restrict(G.usbStore, s->serial, 0, 1);
    }
  }
  pthread_mutex_lock(&mu);
  s->info.rechecking = 0;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
  release(s);
  return NULL;
}

static long long next_gap(Session *s, long long from, long long *end) {
  for (;;) {
    pthread_mutex_lock(&mu);
    unsigned written = s->written;
    pthread_mutex_unlock(&mu);
    long long gap = disk_gap(s, from, end);
    /* No-USB mode: download straight across tiny saved pieces (embedded-subtitle reads). */
    while (!s->usbActive && *end < s->size) {
      long long e2, after = disk_gap(s, *end, &e2);
      if (after <= *end || after - *end >= 64 * 1024) break;
      *end = e2;
    }
    pthread_mutex_lock(&mu);
    if (written != s->written) { pthread_mutex_unlock(&mu); continue; }
    long long next = gap;
    if (!s->usbActive) {
      for (int i = 0; i < s->ramCount; i++) {
        const RamSlot *r = &s->ram[i];
        if (r->start <= gap && r->start + r->len > gap) {
          if (r->start + r->len > next) next = r->start + r->len;
        }
        if (r->start > gap && r->start < *end) *end = r->start;
      }
    }
    for (int i = 0; i < s->count; i++) {
      Pending *b = &s->pending[(s->first + i) % PENDING];
      if (b->at <= gap && b->at + b->len > gap) {
        if (b->at + b->len > next) next = b->at + b->len;
      }
      if (b->at > gap && b->at < *end) *end = b->at;
    }
    if (s->et.state == 3 && s->et.buf) {
      long long etEnd = s->et.start + s->et.len;
      if (s->et.start <= gap && etEnd > gap) {
        if (etEnd > next) next = etEnd;
      } else if (s->et.start > gap && s->et.start < *end) {
        *end = s->et.start;
      }
    }
    if (s->tempStart <= gap && s->tempStart + s->tempLen > gap) {
      if (s->tempStart + s->tempLen > next) next = s->tempStart + s->tempLen;
    } else if (s->tempLen && s->tempStart > gap && s->tempStart < *end) {
      *end = s->tempStart;
    }
    pthread_mutex_unlock(&mu);
    if (next == gap) return gap;
    from = next;
  }
}

static void sf_prune_locked(Session *s, double now, unsigned char **freed, int *nFreed, int cap);
static void produce(Session *s, NetPipe *net, NetPipe *probeNet, ProbeState *ps) {
  TailBg *tailBg = NULL;
  s->temp = malloc(VCS_BLOCK);
  int r = net && s->temp ? prepare(s, net, probeNet, ps, &tailBg) : -VC_BYPASS;
  if (r != 1) fail_session(s, -r);
  else start_writer(s);
  int failures = 0;
  long long through = 0, previous = 0;
  while (r == 1) {
    pthread_mutex_lock(&mu);
    if (alive(s) && G.background) {
      int doBgSnap = !s->bgSnapDone;
      s->bgSnapDone = 1;
      pthread_mutex_unlock(&mu);
      if (doBgSnap) {
        if (s->tempLen) commit(s);
        save_bookmark_snapshot(s, SNAP_BG_BUDGET_S, "background");
      }
      pthread_mutex_lock(&mu);
      while (alive(s) && G.background) pthread_cond_wait(&cv, &mu);
      if (alive(s) && !G.background) s->bgSnapDone = 0;
    }
    if (!alive(s)) { pthread_mutex_unlock(&mu); break; }
    double now = mono();
    if (pause_save_due_locked(s, now)) {
      pthread_mutex_unlock(&mu);
      if (s->tempLen) commit(s);
      int ok = save_bookmark_snapshot(s, 0, "pause");
      pthread_mutex_lock(&mu);
      s->pauseSavedThisPause = 1;
      if (ok) { s->pauseSaveCount++; s->lastPauseSaveAt = mono(); }
      pthread_mutex_unlock(&mu);
      continue;
    }
    if (!s->assist.busy && !s->tailBusy && s->recheckAt && time(NULL) >= s->recheckAt && s->lastAdvance > 0 &&
        now - s->lastAdvance < 3 && !s->info.waiting && s->want < 0 &&
        s->info.window.ahead >= VCS_BLOCK) {
      s->recheckAt = 0;
      s->refs++;
      s->info.rechecking = spawn(recheck_file, s);
      if (!s->info.rechecking) s->refs--;
    }
    if (s->hint >= 0 && now >= s->hintUntil) { s->hint = -1; s->hintLast = -1; s->hintFull = 0; }
    int hinted = hinting(s);
    int tailBusy = s->tailBusy;
    long long focus = hinted ? s->hint : s->want >= 0 ? s->want : s->cursor;
    long long actual = hinted ? s->hint : s->mark >= 0 ? s->mark : s->cursor;
    long long capacity = s->info.window.capacity;
    unsigned change = s->change;
    int demand = !hinted && s->want >= 0;
    long long tempStart = s->tempStart, tempEnd = tempStart + s->tempLen;
    long long ramPauseAt = 0, ramResumeAt = 0;
    if (!s->usbActive) ram_pause_bounds_locked(s, &ramPauseAt, &ramResumeAt);
    unsigned char *sfFreed[SIDE_FLIGHTS], *etPrune = NULL;
    int nSfFreed = 0;
    if (s->info.mediaBytes > 0) {
      sf_prune_locked(s, now, sfFreed, &nSfFreed, SIDE_FLIGHTS);
      if (!s->resumeActive && !s->usbActive && s->et.state == 3 && s->et.buf && now - s->begin > 15.0) {
        etPrune = s->et.buf; s->et.buf = NULL; s->et.len = 0; s->et.cap = 0; s->et.state = 4;
      }
    }
    pthread_mutex_unlock(&mu);
    for (int i = 0; i < nSfFreed; i++) free(sfFreed[i]);
    free(etPrune);
    snapshot(s);
    if (demand || hinted || focus < previous || focus > through) through = focus;
    previous = focus;
    long long end, gap = next_gap(s, through, &end);
    if (tailBusy && end > s->size - SAMPLE) end = s->size - SAMPLE;

    if (!s->usbActive) {
      /* No-USB mode: stream continuously up to EOF (or hint goal) and throttle
         backpressure via curl_easy_pause when 48 MiB ahead of playhead is full. */
      long long goal = hinted ? focus + (HINT_BYTES < capacity / 2 ? HINT_BYTES : capacity / 2 > VCS_BLOCK ? capacity / 2 : VCS_BLOCK)
                              : s->size;
      if (!demand && !hinted && gap >= ramPauseAt) end = gap;
      else if (end > goal) end = goal;
      if (end > gap + GET_WINDOW && !hinted) end = gap + GET_WINDOW;
    } else {
      long long budget = capacity * 7 / 10;
      long long goal = actual + budget;
      long long lead = capacity / 4;
      if (lead < 8 * MIB) lead = 8 * MIB;
      if (lead > 32 * MIB) lead = 32 * MIB;
      if (focus < actual - capacity / 5 || goal < focus + lead) goal = focus + lead;
      if (demand && goal < focus + VCS_BLOCK) goal = focus + VCS_BLOCK;
      if (hinted) goal = focus + (HINT_BYTES < capacity / 4 ? HINT_BYTES : capacity / 4 > VCS_BLOCK ? capacity / 4 : VCS_BLOCK);
      if (end > goal) {
        long long base = gap == tempEnd ? tempStart : gap;
        long long top = goal > base ? base + (goal - base) / VCS_BLOCK * VCS_BLOCK : base;
        if (top <= gap && focus == gap) top = base + VCS_BLOCK;
        if (end > top) end = top;
      }
      if (!demand && !hinted && gap - focus >= 64 * MIB && end < s->size && end - gap < 16 * MIB &&
          end >= goal - VCS_BLOCK) end = gap;
      if (end > gap + GET_WINDOW) end = gap + GET_WINDOW;
    }

    if (gap >= end) {
      if (!commit(s)) break;
      pthread_mutex_lock(&mu);
      if (hinted && s->change == change) s->hintFull = 1;
      else {
        if (demand && s->change == change) s->want = -1;
        if (alive(s) && s->change == change && s->want < 0) wait_ms(s->tailBusy ? 50 : 500);
      }
      pthread_mutex_unlock(&mu);
      continue;
    }
    if (gap != tempEnd && !commit(s)) break;
    pthread_mutex_lock(&mu);
    if (s->change != change || G.background || !alive(s)) { pthread_mutex_unlock(&mu); continue; }
    if (demand) s->want = -1;
    s->hintFetching = hinted;
    if (!s->tempLen) s->tempStart = gap;
    if (!s->lastData || mono() - s->lastData > 1) { s->sampleAt = mono(); s->sampleBytes = 0; }
    int paired = plan_read(s, gap, &end, hinted);
    s->next = gap; s->fetching = end + (paired ? ASSIST_BYTES : 0);
    pthread_mutex_unlock(&mu);
    Transfer tx = {.s=s, .producer=1, .change=change, .from=gap, .end=end, .hinted=hinted};
    int rc = fetch(net, &tx);
    rc = finish_read(s, &tx, paired, rc);
    if (rc == 1) through = tx.pos;
    pthread_mutex_lock(&mu);
    s->fetching = 0; s->hintFetching = 0;
    if (tx.pivot || tx.pauseSnap || rc == 1) failures = 0;
    else if (alive(s)) {
      if (hinted && rc != -VC_CHANGED) {
        double tNow = mono();
        if (tx.reply.code == 429 || tx.reply.code >= 500) {
          double until = tNow + vc_retry_after(&tx.reply, (long long)time(NULL), 5, 60);
          if (until > s->hintBackoffUntil) s->hintBackoffUntil = until;
          s->hint = -1; s->hintLast = -1; s->hintFull = 0;
        } else if (s->change == change) {
          s->hint = -1; s->hintFull = 0; s->hintUntil = tNow + 3.0;
        }
      } else if (rc == -VC_EXPIRED && !hinted && G.bgRenewEnabled && s->persist) {
        pthread_mutex_unlock(&mu);
        VcsFile curF = {0};
        int haveF = (s->resumeActive && vcs_s_get_file(G.resumeStore, s->serial, &curF)) ||
                    (s->usbActive && vcs_s_get_file(G.usbStore, s->serial, &curF));
        int rr = haveF ? renew_and_verify(s, net, &curF, 0) : -VC_EXPIRED;
        pthread_mutex_lock(&mu);
        if (rr == 1) {
          failures = 0;
          through = tx.pos;
          if (s->want < 0) s->want = tx.pos;
        } else if (alive(s)) {
          fail_locked(s, rr < 0 ? -rr : VC_EXPIRED);
        }
      } else if (rc < 0 || ++failures > 3) fail_locked(s, rc < 0 ? -rc : VC_BYPASS);
      else {
        if (tx.reply.code == 429 || tx.reply.code >= 500) {
          double until = mono() + vc_retry_after(&tx.reply, (long long)time(NULL), 5, 60);
          if (until > s->hintBackoffUntil) s->hintBackoffUntil = until;
        }
        if (s->want < 0 && !hinted) s->want = tx.pos;
        wait_ms(tx.reply.code == 429 || tx.reply.code >= 500 ? 900 : 150);
      }
    }
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
  }
  if (tailBg) {
    if (tailBg->started) pthread_join(tailBg->thread, NULL);
    free(tailBg);
  }
  pthread_mutex_lock(&mu);
  int discard = s->discard || r == -VC_CHANGED;
  int expiredLink = s->info.error == VC_EXPIRED || r == -VC_EXPIRED;
  int shutdown = G.shuttingDown;
  int usbLost = s->usbLost || s->info.error == VC_USB_LOST;
  pthread_mutex_unlock(&mu);
  if (!discard && !usbLost && s->tempLen) commit(s);
  if (s->async) {
    pthread_mutex_lock(&mu);
    s->drain = 1; pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    pthread_join(s->writer, NULL);
  }
  /* On Back / source switch / exit / USB unplug: atomically save [-4, +48 MiB]
     bookmark snapshot to internal TV resume store (bounded so next film never stalls). */
  if (!discard) {
    double budget = shutdown ? SNAP_SHUTDOWN_BUDGET_S : usbLost ? SNAP_BG_BUDGET_S : SNAP_CLOSE_BUDGET_S;
    save_bookmark_snapshot(s, budget, shutdown ? "exit" : usbLost ? "usb-unplug" : "close");
  }
  snapshot(s);
  pthread_mutex_lock(&mu);
  VcacheStats stats = s->info;
  pthread_mutex_unlock(&mu);
  fprintf(stderr, "[vcache] media %.1f MiB, auxiliary %.1f MiB, reads >=100ms %d, longest read %.0f ms, write %.0f ms\n",
          stats.mediaBytes / (double)MIB, stats.sideBytes / (double)MIB, stats.slowReads,
          stats.maxReadMs, stats.maxWriteMs);
  if (expiredLink) {
    if (s->resumeActive) vcs_s_freshness(G.resumeStore, s->serial, 0, 0, 1);
    if (s->usbActive) vcs_s_freshness(G.usbStore, s->serial, 0, 0, 1);
  }
  if (s->resumeActive && !vcs_s_end(G.resumeStore, s->serial, discard))
    fprintf(stderr, "[vcache] resume checkpoint failed\n");
  if (s->usbActive && !vcs_s_end(G.usbStore, s->serial, discard))
    fprintf(stderr, "[vcache] usb checkpoint failed\n");
  if (usbLost) {
    vcs_s_reset(G.usbStore);
    pthread_mutex_lock(&mu);
    G.usbReady = 0;
    pthread_mutex_unlock(&mu);
  }
  if (r == -VC_CHANGED || r == -VC_EXPIRED) {
    if (G.resumeStore) vcs_s_invalidate(G.resumeStore, &s->scope, &s->request, discard);
    if (G.usbStore && G.usbReady) vcs_s_invalidate(G.usbStore, &s->scope, &s->request, discard);
  }
}

static int send_all(int fd, const void *p, int len) {
  const unsigned char *data = p;
  while (len > 0) {
    ssize_t n = send(fd, data, (size_t)len, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return 0;
    len -= (int)n; data += n;
  }
  return 1;
}
static void status(int fd, int code, const char *msg, long long size) {
  char header[300], extra[100] = "";
  if (code == 416) snprintf(extra, sizeof extra, "Content-Range: bytes */%lld\r\n", size);
  int n = snprintf(header, sizeof header, "HTTP/1.1 %d %s\r\n%sContent-Length: 0\r\nConnection: close\r\n\r\n", code, msg, extra);
  send_all(fd, header, n);
}
static int headers(int fd, char *buf, size_t cap) {
  size_t used = 0; double start = mono();
  while (used + 1 < cap && mono() - start < 6) {
    ssize_t n = recv(fd, buf + used, cap - used - 1, 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0 || memchr(buf + used, 0, (size_t)n)) return 0;
    used += (size_t)n; buf[used] = 0;
    if (strstr(buf, "\r\n\r\n")) return 1;
  }
  return 0;
}
static int send_headers(int fd, long long size, long long from, long long end, int range, int format) {
  char buf[640], cr[140] = "";
  if (range) snprintf(cr, sizeof cr, "Content-Range: bytes %lld-%lld/%lld\r\n", from, end - 1, size);
  int n = snprintf(buf, sizeof buf,
    "HTTP/1.1 %s\r\nAccept-Ranges: bytes\r\nContent-Type: %s\r\n"
    "Content-Length: %lld\r\n%sCache-Control: no-store\r\nConnection: close\r\n\r\n",
    range ? "206 Partial Content" : "200 OK", vc_type(format), end - from, cr);
  return send_all(fd, buf, n);
}
static int in_memory(Session *s, long long pos, unsigned char *p, int n) {
  for (int i = -1; i < s->count; i++) {
    Pending b = i < 0 ? (Pending){s->temp, s->tempStart, s->tempLen} :
                        s->pending[(s->first + i) % PENDING];
    if (!b.data || pos < b.at || pos >= b.at + b.len) continue;
    int off = (int)(pos - b.at);
    if (n > b.len - off) n = b.len - off;
    memcpy(p, b.data + off, (size_t)n);
    return n;
  }
  if (s->et.state == 3 && s->et.buf && pos >= s->et.start && pos < s->et.start + s->et.len) {
    int off = (int)(pos - s->et.start);
    if (n > s->et.len - off) n = s->et.len - off;
    memcpy(p, s->et.buf + off, (size_t)n);
    return n;
  }
  if (!s->usbActive) return ram_read_locked(s, pos, p, n);
  return 0;
}
static int local(Session *s, long long pos, unsigned char *p, int n) {
  pthread_mutex_lock(&mu);
  int got = in_memory(s, pos, p, n);
  pthread_mutex_unlock(&mu);
  return got ? got : disk_read(s, pos, p, n);
}
static int disconnected(int fd) {
  struct pollfd p = {fd, POLLIN, 0};
  if (poll(&p, 1, 0) <= 0) return 0;
  char byte; return recv(fd, &byte, 1, MSG_DONTWAIT | MSG_PEEK) == 0 || (p.revents & (POLLERR | POLLHUP | POLLNVAL));
}
static void waiting(Client *c, int on) { /* under mu */
  if (c->waiting == on) return;
  c->waiting = on;
  c->s->info.waiting += on ? 1 : -1;
}
static int read_at(Client *c, long long pos, unsigned char *buf, int len) {
  Session *s = c->s;
  double began = mono(), moved = began; unsigned w0 = 0; long long n0 = -1;
  int result = 0;
  long long landed = -1, have = 0, missed = -1, missedBy = 0; double age = 0;
  for (;;) {
    pthread_mutex_lock(&mu);
    if (n0 < 0 || s->written != w0 || s->next != n0) { w0 = s->written; n0 = s->next; moved = mono(); }
    int n = in_memory(s, pos, buf, len);
    if (!n && !(pos >= s->next && pos < s->fetching)) {
      unsigned written = s->written;
      pthread_mutex_unlock(&mu);
      n = disk_read(s, pos, buf, len);
      pthread_mutex_lock(&mu);
      if (!n && written != s->written) { pthread_mutex_unlock(&mu); continue; }
      if (!n) n = in_memory(s, pos, buf, len);
    }
    double elapsed = mono() - began;
    if (!alive(s)) { pthread_mutex_unlock(&mu); break; }
    int leader = c->primary && c->seq == s->leader;
    if (leader && near_hint(s, pos)) {
      long long top = s->hintFull ? s->hint + HINT_BYTES : s->hintFetching && s->next > s->hint ? s->next : s->hint;
      landed = pos; age = mono() - s->hintAt; have = top > pos ? top - pos : 0;
      s->hint = -1; s->hintFull = 0; s->hintUntil = mono() + 1.5; pthread_cond_broadcast(&cv);
    }
    if (n) {
      if (leader) {
        if (!s->info.firstReadMs) s->info.firstReadMs = (float)(elapsed * 1000);
        if (elapsed >= .1) s->info.slowReads++;
        if (elapsed * 1000 > s->info.maxReadMs) s->info.maxReadMs = (float)(elapsed * 1000);
        s->cursor = pos + n;
      }
      result = n;
      pthread_mutex_unlock(&mu); break;
    }
    if (mono() - moved > READ_TIME || elapsed > 3 * READ_TIME) {
      if (leader && !G.background) fail_locked(s, VC_BYPASS);
      pthread_mutex_unlock(&mu); break;
    }
    if (leader) waiting(c, 1);
    if (s->verified && !G.background) {
      int near = s->fetching && pos >= s->next && pos <= s->fetching &&
                 pos - s->next < (leader ? VCS_BLOCK : 8 * MIB);
      if (leader) {
        int held = hinting(s) && c->seq <= s->hintSeq && elapsed < 2.0;
        if (!near && s->want != pos) {
          if (!held && s->hint >= 0 && c->seq > s->hintSeq) { missed = pos; missedBy = pos - s->hint; }
          s->want = pos; s->cursor = pos;
          if (!held) {
            if (s->hint >= 0) {
              if (c->seq <= s->hintSeq) { s->hintLast = s->hint; s->hintUntil = mono() + 1.5; }
              else s->hintLast = -1;
              s->hint = -1; s->hintFull = 0;
            }
            s->change++;
          }
          pthread_cond_broadcast(&cv);
        } else if (s->want == pos && s->hint >= 0 && !held) {
          if (c->seq <= s->hintSeq) { s->hintLast = s->hint; s->hintUntil = mono() + 1.5; }
          else s->hintLast = -1;
          s->hint = -1; s->hintFull = 0; if (s->hintFetching) s->change++;
          pthread_cond_broadcast(&cv);
        }
      } else if (!near || elapsed > 1.0) {
        result = -1; pthread_mutex_unlock(&mu); break;
      }
    }
    wait_ms(120);
    pthread_mutex_unlock(&mu);
    if (disconnected(c->fd)) break;
  }
  pthread_mutex_lock(&mu); waiting(c, 0); pthread_mutex_unlock(&mu);
  if (landed >= 0) fprintf(stderr, "[vcache] the seek found %.1f MiB fetched ahead at its place (asked %.1f s before)\n", have / (double)MIB, age);
  if (missed >= 0) fprintf(stderr, "[vcache] a new read at %lld, %+.1f MiB from the place fetched ahead: that fetch given up\n", missed, missedBy / (double)MIB);
  return result;
}

static long long sf_used_bytes_locked(const Session *s) {
  long long used = 0;
  for (int i = 0; i < SIDE_FLIGHTS; i++)
    if (s->sf[i].buf) used += s->sf[i].end - s->sf[i].start;
  return used;
}
static int sf_evict_oldest_locked(Session *s, unsigned char **freed, int *nFreed, int cap) {
  if (*nFreed >= cap) return 0;
  int old = -1; double oldAt = 1e30;
  for (int i = 0; i < SIDE_FLIGHTS; i++) {
    SideFlight *sf = &s->sf[i];
    if (sf->buf && sf->done && sf->refs == 0 && sf->doneAt < oldAt) {
      old = i; oldAt = sf->doneAt;
    }
  }
  if (old < 0) return 0;
  freed[(*nFreed)++] = s->sf[old].buf;
  memset(&s->sf[old], 0, sizeof s->sf[old]);
  return 1;
}
static void sf_prune_locked(Session *s, double now, unsigned char **freed, int *nFreed, int cap) {
  long long doneBytes = 0;
  for (int i = 0; i < SIDE_FLIGHTS; i++) {
    SideFlight *sf = &s->sf[i];
    if (!sf->buf) continue;
    if (sf->done && sf->refs == 0) {
      if (sf->failed || now - sf->doneAt > 10.0) {
        if (*nFreed >= cap) { doneBytes += sf->end - sf->start; continue; }
        freed[(*nFreed)++] = sf->buf;
        memset(sf, 0, sizeof *sf);
      } else {
        doneBytes += sf->end - sf->start;
      }
    }
  }
  while (doneBytes > SIDE_CACHE_MAX && *nFreed < cap) {
    int old = -1; double oldAt = 1e30;
    for (int i = 0; i < SIDE_FLIGHTS; i++) {
      SideFlight *sf = &s->sf[i];
      if (sf->buf && sf->done && sf->refs == 0 && sf->doneAt < oldAt) {
        old = i; oldAt = sf->doneAt;
      }
    }
    if (old < 0) break;
    doneBytes -= s->sf[old].end - s->sf[old].start;
    freed[(*nFreed)++] = s->sf[old].buf;
    memset(&s->sf[old], 0, sizeof s->sf[old]);
  }
}
static int side_read(Client *c, long long pos, unsigned char *p, int n) {
  Session *s = c->s;
  double start = mono();
  int origN = n;
  int useSf = 1;
  /* 1. Wait for verification, early tail (if overlapping), or an in-flight SideFlight
        WITHOUT occupying one of the 2 HTTP lanes. */
retry:
  n = origN;
  unsigned char *etDrop = NULL;
  pthread_mutex_lock(&mu);
  while (alive(s) && !G.background && mono() - start < 8) {
    if (!s->verified) { wait_ms(50); continue; }
    if (s->et.started && (s->et.state == 1 || s->et.state == 2) &&
        s->size > 0 && pos + n > s->size - TAIL_KEEP) {
      double etRef = s->et.lastDataAt > 0 ? s->et.lastDataAt : s->et.startedAt;
      if (!s->et.gotData && s->verifiedAt > etRef) etRef = s->verifiedAt;
      if ((s->et.state == 1 && etRef > 0 && mono() - etRef > 1.5) || mono() - start > 6.0) {
        et_drop_locked(s, &etDrop);
        break;
      }
      wait_ms(40); continue;
    }
    break;
  }
  if (!alive(s) || !s->verified || G.background) { pthread_mutex_unlock(&mu); free(etDrop); return 0; }
  unsigned char *freed[SIDE_FLIGHTS * 2]; int nFreed = 0;
  sf_prune_locked(s, mono(), freed, &nFreed, SIDE_FLIGHTS * 2);
  /* Check verified earlyTail or existing SideFlight covering `pos`. */
  int got = in_memory(s, pos, p, n);
  if (got) {
    pthread_mutex_unlock(&mu);
    free(etDrop);
    for (int i = 0; i < nFreed; i++) free(freed[i]);
    return got;
  }
  SideFlight *hitSf = NULL;
  if (useSf) {
    for (int i = 0; i < SIDE_FLIGHTS; i++) {
      SideFlight *sf = &s->sf[i];
      if (sf->buf && !sf->failed && sf->start <= pos && pos < sf->end) {
        hitSf = sf;
        sf->refs++;
        break;
      }
    }
  }
  if (hitSf) {
    int off = (int)(pos - hitSf->start);
    while (!hitSf->done && !hitSf->failed && hitSf->filled <= off &&
           alive(s) && !G.background && mono() - start < 8) {
      wait_ms(40);
    }
    int avail = hitSf->filled - off;
    if (avail > 0) {
      got = avail < n ? avail : n;
      memcpy(p, hitSf->buf + off, (size_t)got);
    }
    hitSf->refs--;
    sf_prune_locked(s, mono(), freed, &nFreed, SIDE_FLIGHTS * 2);
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    free(etDrop);
    for (int i = 0; i < nFreed; i++) free(freed[i]);
    if (got > 0) return got;
  } else {
    pthread_mutex_unlock(&mu);
    free(etDrop);
    for (int i = 0; i < nFreed; i++) free(freed[i]);
  }

  /* 2. Check disk before acquiring an HTTP lane. */
  got = local(s, pos, p, n);
  if (got) return got;

  /* 3. Acquire an HTTP lane and re-check memory/disk/SideFlight under mu. */
  Lane *lane = NULL;
  pthread_mutex_lock(&mu);
  while (alive(s) && !G.background && mono() - start < 8) {
    if (s->verified) {
      for (int i = 0; i < LANES; i++) if (!s->lane[i].busy) { lane = &s->lane[i]; break; }
      if (lane) { lane->busy = 1; break; }
    }
    wait_ms(s->verified ? 100 : 50);
  }
  if (!lane) { pthread_mutex_unlock(&mu); return 0; }
  if (useSf) {
    /* If another thread started a SideFlight covering `pos` while we waited, join it without holding a lane. */
    for (int i = 0; i < SIDE_FLIGHTS; i++) {
      SideFlight *sf = &s->sf[i];
      if (sf->buf && !sf->failed && sf->start <= pos && pos < sf->end) {
        lane->busy = 0; pthread_cond_broadcast(&cv); pthread_mutex_unlock(&mu);
        goto retry;
      }
    }
  }
  /* Trim request to fetch ONLY the missing prefix if earlyTail or a SideFlight starts inside (pos, pos+n). */
  long long reqEnd = pos + n;
  if (s->et.state == 3 && s->et.buf)
    reqEnd = vc_trim_end_for_span(pos, reqEnd, s->et.start, s->et.start + s->et.len);
  if (useSf) {
    for (int i = 0; i < SIDE_FLIGHTS; i++) {
      SideFlight *sf = &s->sf[i];
      if (sf->buf && !sf->failed)
        reqEnd = vc_trim_end_for_span(pos, reqEnd, sf->start, sf->end);
    }
  }
  got = in_memory(s, pos, p, n);
  if (got) { lane->busy = 0; pthread_cond_broadcast(&cv); pthread_mutex_unlock(&mu); return got; }
  n = (int)(reqEnd - pos);
  if (n <= 0) { lane->busy = 0; pthread_cond_broadcast(&cv); pthread_mutex_unlock(&mu); return 0; }
  pthread_mutex_unlock(&mu);

  got = local(s, pos, p, n);
  if (!got) {
    long long end;
    long long gap = disk_gap(s, pos, &end);
    if (gap == pos && end > pos && end - pos < n) n = (int)(end - pos);
    int allocN = n;
    unsigned char *sfBuf = NULL;
    if (useSf && allocN > 0 && allocN <= SIDE_CACHE_MAX) sfBuf = malloc((size_t)allocN);
    SideFlight *ownSf = NULL;
    nFreed = 0;
    pthread_mutex_lock(&mu);
    got = in_memory(s, pos, p, n);
    if (got) {
      lane->busy = 0; pthread_cond_broadcast(&cv); pthread_mutex_unlock(&mu);
      free(sfBuf);
      return got;
    }
    if (useSf) {
      for (int i = 0; i < SIDE_FLIGHTS; i++) {
        SideFlight *sf = &s->sf[i];
        if (sf->buf && !sf->failed && sf->start <= pos && pos < sf->end) {
          lane->busy = 0; pthread_cond_broadcast(&cv); pthread_mutex_unlock(&mu);
          free(sfBuf);
          goto retry;
        }
      }
    }
    long long reqEnd2 = pos + n;
    if (s->et.state == 3 && s->et.buf)
      reqEnd2 = vc_trim_end_for_span(pos, reqEnd2, s->et.start, s->et.start + s->et.len);
    if (useSf) {
      for (int i = 0; i < SIDE_FLIGHTS; i++) {
        SideFlight *sf = &s->sf[i];
        if (sf->buf && !sf->failed)
          reqEnd2 = vc_trim_end_for_span(pos, reqEnd2, sf->start, sf->end);
      }
    }
    n = (int)(reqEnd2 - pos);
    if (n <= 0) {
      lane->busy = 0; pthread_cond_broadcast(&cv); pthread_mutex_unlock(&mu);
      free(sfBuf);
      return 0;
    }
    if (useSf && sfBuf && n <= allocN) {
      sf_prune_locked(s, mono(), freed, &nFreed, SIDE_FLIGHTS * 2);
      /* Enforce strict SIDE_CACHE_MAX cap across in-flight + cached SideFlights. */
      while (sf_used_bytes_locked(s) + n > SIDE_CACHE_MAX &&
             sf_evict_oldest_locked(s, freed, &nFreed, SIDE_FLIGHTS * 2)) {}
      if (sf_used_bytes_locked(s) + n <= SIDE_CACHE_MAX) {
        for (int i = 0; i < SIDE_FLIGHTS; i++) {
          if (!s->sf[i].buf) { ownSf = &s->sf[i]; break; }
        }
        if (!ownSf && sf_evict_oldest_locked(s, freed, &nFreed, SIDE_FLIGHTS * 2)) {
          for (int i = 0; i < SIDE_FLIGHTS; i++) {
            if (!s->sf[i].buf) { ownSf = &s->sf[i]; break; }
          }
        }
      }
      if (ownSf) {
        ownSf->buf = sfBuf;
        ownSf->start = pos;
        ownSf->end = pos + n;
        ownSf->filled = 0;
        ownSf->done = 0;
        ownSf->failed = 0;
        ownSf->refs = 1;
        ownSf->doneAt = 0;
      }
    }
    pthread_mutex_unlock(&mu);
    for (int i = 0; i < nFreed; i++) free(freed[i]);
    if (!ownSf) free(sfBuf);
    if (!lane->net) lane->net = net_pipe_new();
    Transfer x = {.s=s, .from=pos, .end=pos+n, .out=p, .sf=ownSf};
    int rc = lane->net ? fetch(lane->net, &x) : 0;
    if (ownSf) {
      nFreed = 0;
      pthread_mutex_lock(&mu);
      if (rc == 1 && ownSf->filled == n) {
        memcpy(p, ownSf->buf, (size_t)n);
        got = n;
        ownSf->done = 1;
        ownSf->doneAt = mono();
      } else {
        ownSf->failed = 1;
        ownSf->done = 1;
        ownSf->doneAt = mono();
      }
      ownSf->refs--;
      sf_prune_locked(s, mono(), freed, &nFreed, SIDE_FLIGHTS * 2);
      pthread_cond_broadcast(&cv);
      pthread_mutex_unlock(&mu);
      for (int i = 0; i < nFreed; i++) free(freed[i]);
    } else if (rc == 1) {
      got = n;
    }
    if (rc == 1 && got == n) {
      pthread_mutex_lock(&mu);
      int structural = pos < 4 * MIB || pos + n > s->size - TAIL_KEEP;
      int save = alive(s) && s->startupBlocks < 12 &&
                 (structural || (mono() - s->begin < 12 && n >= 64 * 1024));
      if (save) s->startupBlocks++;
      pthread_mutex_unlock(&mu);
      if (save) {
        if (s->resumeActive && s->persist && !vcs_s_has_range(G.resumeStore, s->serial, pos, n))
          vcs_s_put(G.resumeStore, s->serial, pos, p, n, 1);
        if (s->usbActive)
          vcs_s_put(G.usbStore, s->serial, pos, p, n, 1);
      }
    } else if (rc == -VC_CHANGED ||
               (c->primary && rc < 0 && !(rc == -VC_EXPIRED && G.bgRenewEnabled && s->persist && s->provider))) {
      fail_session(s, -rc);
    }
  }
  pthread_mutex_lock(&mu);
  lane->busy = 0; pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
  return got;
}
static void request(Client *c) {
  Session *s = c->s; int fd = c->fd;
  char buf[8192], verb[8], path[160], version[20];
  if (!headers(fd, buf, sizeof buf) || sscanf(buf, "%7s %159s %19s", verb, path, version) != 3 ||
      strncmp(version, "HTTP/1.", 7)) { status(fd, 400, "Bad Request", 0); return; }
  int head = !strcmp(verb, "HEAD"), player = !strcmp(path, s->play);
  if (!player && strcmp(path, s->read)) { status(fd, 404, "Not Found", 0); return; }
  if (!head && strcmp(verb, "GET")) { status(fd, 405, "Method Not Allowed", 0); return; }
  char *range = NULL;
  for (char *p = strstr(buf, "\r\n") + 2; *p && *p != '\r'; ) {
    char *q = strstr(p, "\r\n"); if (!q) return;
    *q = 0;
    if (!strncasecmp(p, "range:", 6)) {
      if (range) { status(fd, 400, "Bad Request", 0); return; }
      range = p + 6;
    }
    p = q + 2;
  }
  double at = mono();
  pthread_mutex_lock(&mu);
  while (alive(s) && !s->info.ready && mono() - at < PROBE_TIME) wait_ms(250);
  int ready = alive(s) && s->info.ready;
  long long size = s->size; int format = s->format;
  pthread_mutex_unlock(&mu);
  if (!ready) { status(fd, 503, "Unavailable", 0); return; }
  long long pos, end;
  if (!vc_range(range, size, &pos, &end)) { status(fd, 416, "Range Not Satisfiable", size); return; }
  if (head) { send_headers(fd, size, pos, end, range != NULL, format); return; }
  int tail = size > 8 * MIB && pos >= size - TAIL_KEEP;
  pthread_mutex_lock(&mu);
  c->primary = player && end - pos > 2 && !tail;
  if (c->primary) {
    c->seq = ++s->seq; s->leader = c->seq;
    s->cursor = pos; s->want = -1;
    pthread_cond_broadcast(&cv);
  }
  pthread_mutex_unlock(&mu);
  unsigned char *p = malloc(SEND_SIZE);
  if (!p) { status(fd, 503, "Unavailable", 0); return; }
  int sent = 0, tried = 0;
  long long startPos = pos;
  void *parser = NULL;
  while (pos < end) {
    /* In no-USB mode, AVPlay's demuxer will otherwise pull 50-64 MiB ahead over
       loopback, overflowing our 52 MiB RAM ring and evicting s->mark (which drops
       P.vc.ahead to 0 s, pauses seek previews, and loses the resume snapshot on
       close). Pace the active primary reader once AVPlay already holds paceAhead
       (up to 38 MiB: ~4 s of an 80 GB remux, ~18 s of a 16 GB film) ahead of the
       confirmed advancing playhead, with a 2.5 s keepalive and automatic release
       whenever playback stops advancing, pauses, seeks, or lacks cue alignment. */
    if (sent && c->primary) {
      double paceStart = mono();
      int drop = 0;
      for (;;) {
        pthread_mutex_lock(&mu);
        int hold = alive(s) && !s->usbActive && c->seq == s->leader && !G.background &&
                   s->pausedSince <= 0 && s->want < 0 && s->mark >= 0 && s->markExact &&
                   startPos <= s->mark + 4 * MIB && s->ramCapBlocks >= 20;
        if (hold) {
          double now = mono();
          long long paceAhead = (long long)(s->ramCapBlocks - 7) * VCS_BLOCK;
          if (paceAhead > 38 * MIB) paceAhead = 38 * MIB;
          if (s->lastAdvance <= 0 || now - s->lastAdvance >= 1.8 || now - paceStart >= 2.5 ||
              pos < s->mark + paceAhead || pos >= s->mark + 64 * MIB)
            hold = 0;
          else
            wait_ms(50);
        }
        int stillAlive = alive(s);
        pthread_mutex_unlock(&mu);
        if (!stillAlive || disconnected(fd)) { drop = 1; break; }
        if (!hold) break;
      }
      if (drop) break;
    }
    int n = (int)(end - pos < SEND_SIZE ? end - pos : SEND_SIZE);
    int got = read_at(c, pos, p, n);
    if (got < 0) {
      int want = (int)(end - pos < VCS_BLOCK ? end - pos : VCS_BLOCK);
      if (want > SEND_SIZE) {
        unsigned char *tmp = realloc(p, (size_t)want);
        if (!tmp) break;
        p = tmp;
      }
      got = side_read(c, pos, p, want);
    }
    if (!got) { if (!sent) status(fd, 503, "Unavailable", 0); break; }
    if (!sent && !send_headers(fd, size, pos, end, range != NULL, format)) break;
    sent = 1;
    if (!send_all(fd, p, got)) break;
    pthread_mutex_lock(&mu);
    int leader = c->primary && c->seq == s->leader && alive(s);
    int attach = leader && !tried && s->tap.open;
    int stop = !alive(s) || (c->primary && !leader && end - pos - got > 32 * MIB);
    pthread_mutex_unlock(&mu);
    if (attach) { tried = 1; parser = s->tap.open(s->tapUser, pos); }
    if (leader && parser) s->tap.feed(parser, p, got);
    pos += got;
    if (stop) break;
  }
  if (parser) s->tap.close(parser);
  free(p);
}
static void *client_thread(void *arg) {
  Client *c = arg; Session *s = c->s;
  request(c);
  pthread_mutex_lock(&mu);
  int fd = c->fd; c->fd = -1;
  pthread_mutex_unlock(&mu);
  close(fd); release(s); return NULL;
}
static int spawn(void *(*entry)(void *), void *ud) {
  pthread_t t;
  pthread_attr_t attr; pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  pthread_attr_setstacksize(&attr, 512 * 1024);
  int rc = pthread_create(&t, &attr, entry, ud); pthread_attr_destroy(&attr);
  return !rc;
}
static int spawn_joinable(pthread_t *t, void *(*entry)(void *), void *ud) {
  pthread_attr_t attr; pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 512 * 1024);
  int rc = pthread_create(t, &attr, entry, ud); pthread_attr_destroy(&attr);
  return !rc;
}
static void *serve(void *arg) {
  Session *s = arg;
  int listener = s->listener;
  for (;;) {
    pthread_mutex_lock(&mu); int running = alive(s); pthread_mutex_unlock(&mu);
    if (!running) break;
    struct pollfd p = {listener, POLLIN, 0};
    int rc = poll(&p, 1, 400);
    if (!rc || (rc < 0 && errno == EINTR)) continue;
    if (rc < 0 || !(p.revents & POLLIN)) break;
    int fd = accept(listener, NULL, NULL);
    if (fd < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == ECONNABORTED) continue;
      break;
    }
    int yes = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
    struct timeval tv = {5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    tv.tv_sec = 15;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    pthread_mutex_lock(&mu);
    Client *c = NULL;
    if (alive(s)) for (int i = 0; i < CLIENTS; i++) if (s->client[i].fd < 0) {
      c = &s->client[i]; *c = (Client){.s=s, .fd=fd}; s->refs++; break;
    }
    pthread_mutex_unlock(&mu);
    if (!c || !spawn(client_thread, c)) {
      if (c) { pthread_mutex_lock(&mu); c->fd = -1; pthread_mutex_unlock(&mu); release(s); }
      close(fd);
    }
  }
  pthread_mutex_lock(&mu);
  s->listener = -1; if (alive(s)) fail_locked(s, VC_BYPASS);
  pthread_mutex_unlock(&mu);
  close(listener); release(s); return NULL;
}
static int listener_open(Session *s, VcacheUrls *urls) {
  unsigned char random[16]; char token[33];
  int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 0;
  ssize_t count = read(fd, random, sizeof random); close(fd);
  if (count != sizeof random) return 0;
  for (int i = 0; i < 16; i++) snprintf(token + i * 2, 3, "%02x", random[i]);
  fd = socket(AF_INET, SOCK_STREAM, 0); if (fd < 0) return 0;
  struct sockaddr_in a = {0}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t len = sizeof a;
  if (bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, CLIENTS) ||
      getsockname(fd, (struct sockaddr *)&a, &len) || fcntl(fd, F_SETFL, O_NONBLOCK)) {
    close(fd); return 0;
  }
  const char *ext = s->format == VC_MP4 ? ".mp4" : s->format == VC_MKV ? ".mkv" :
                    s->format == VC_WEBM ? ".webm" : s->format == VC_AVI ? ".avi" : "";
  snprintf(s->play, sizeof s->play, "/vcp/%s/video%s", token, ext);
  snprintf(s->read, sizeof s->read, "/vcr/%s/video%s", token, ext);
  snprintf(urls->play, sizeof urls->play, "http://127.0.0.1:%d%s", ntohs(a.sin_port), s->play);
  snprintf(urls->read, sizeof urls->read, "http://127.0.0.1:%d%s", ntohs(a.sin_port), s->read);
  s->listener = fd;
  return 1;
}

static int configure_usb_locked_off(const char *usbPath, int limit, int purge, const char *clearGen) {
  if (!usbPath || !*usbPath || !G.usbStore) return 0;
  char udir[1152];
  if (strlen(usbPath) + 24 >= sizeof udir) return 0;
  snprintf(udir, sizeof udir, "%s/video-cache-v1", usbPath);
  if (!limit) {
    struct stat ust;
    if (lstat(udir, &ust) && errno == ENOENT) {
      vcs_s_reset(G.usbStore);
      return 0;
    }
  }
  if (!vcs_s_configure_gen(G.usbStore, udir, limit, purge, clearGen)) return 0;
  return limit > 0;
}

static void *work(void *arg) {
  (void)arg;
  pthread_mutex_lock(&mu);
  for (;;) {
    if (G.migrateLegacy) {
      char root[sizeof G.root];
      strcpy(root, G.root);
      G.migrateLegacy = 0;
      pthread_mutex_unlock(&mu);
      int rc = vcs_remove_legacy_dir(root);
      if (rc == 2) fprintf(stderr, "[vcache] removed legacy internal rolling cache\n");
      pthread_mutex_lock(&mu);
      if (rc > 0) G.migratedDone = 1;
      continue;
    }
    if (G.configure) {
      int limit = G.limit, purge = G.purge, notify = G.notify, usbWanted = G.usbWanted;
      char root[sizeof G.root], usbPath[sizeof G.usbPath], clearGen[sizeof G.clearGen];
      strcpy(root, G.root); strcpy(usbPath, G.usbPath); strcpy(clearGen, G.clearGen);
      G.configure = G.purge = G.notify = G.usbDirty = 0;
      pthread_mutex_unlock(&mu);
      if (purge) {
        net_pipe_free(G.workNet); G.workNet = NULL;
        net_pipe_free(G.probeNet); G.probeNet = NULL;
        memset(&G.probeState, 0, sizeof G.probeState);
      }
      char rdir[1152];
      snprintf(rdir, sizeof rdir, "%s/resume-cache-v1", root);
      /* Internal TV resume store is always active (with or without USB, and
         even when USB Video Cache is Off). Only Clear Cache / logout purges it. */
      int rok = vcs_s_configure(G.resumeStore, rdir, RESUME_LIMIT_MB, purge);
      int uok = 1, uReady = 0;
      if (usbWanted && usbPath[0]) {
        char udir[1152];
        snprintf(udir, sizeof udir, "%s/video-cache-v1", usbPath);
        struct stat ust;
        if (!limit && lstat(udir, &ust) && errno == ENOENT) {
          vcs_s_reset(G.usbStore);
          uok = 1;
          uReady = 0;
        } else {
          uok = vcs_s_configure_gen(G.usbStore, udir, limit, purge, clearGen);
          uReady = uok && limit > 0;
        }
      } else {
        vcs_s_reset(G.usbStore);
      }
      pthread_mutex_lock(&mu);
      G.resumeReady = rok;
      G.usbReady = uReady;
      G.available = G.resumeReady || G.usbReady;
      if (notify) G.result = (rok && (!usbWanted || uok)) ? 1 : -1;
      continue;
    }
    if (G.usbDirty) {
      int limit = G.limit, usbWanted = G.usbWanted;
      char usbPath[sizeof G.usbPath], clearGen[sizeof G.clearGen];
      strcpy(usbPath, G.usbPath); strcpy(clearGen, G.clearGen);
      G.usbDirty = 0;
      pthread_mutex_unlock(&mu);
      vcs_s_reset(G.usbStore);
      int uReady = usbWanted && usbPath[0] ? configure_usb_locked_off(usbPath, limit, 0, clearGen) : 0;
      pthread_mutex_lock(&mu);
      G.usbReady = uReady;
      G.available = G.resumeReady || G.usbReady;
      continue;
    }
    if (G.quit) break;
    Session *s = G.active;
    if (!s || s->serving) { pthread_cond_wait(&cv, &mu); continue; }
    s->serving = 1;
    if (!G.available) { fail_locked(s, VC_BYPASS); continue; }
    s->useResume = G.resumeReady;
    s->useUsb = G.usbReady;
    s->info.ramOnly = !s->useUsb;
    s->ramCapBlocks = s->ramCeiling = RAM_MAX_BLOCKS;
    s->refs++;
    pthread_mutex_unlock(&mu);
    if (!G.workNet) G.workNet = net_pipe_new();
    if (!G.probeNet) G.probeNet = net_pipe_new();
    produce(s, G.workNet, G.probeNet, &G.probeState);
    release(s);
    pthread_mutex_lock(&mu);
  }
  pthread_mutex_unlock(&mu);
  net_pipe_free(G.workNet); G.workNet = NULL;
  net_pipe_free(G.probeNet); G.probeNet = NULL;
  memset(&G.probeState, 0, sizeof G.probeState);
  return NULL;
}

int vcache_limit(const char *v) {
  if (v && !strcmp(v, "0")) return 0;
  if (v && !strcmp(v, "512")) return 512;
  if (v && !strcmp(v, "2048")) return 2048;
  if (v && !strcmp(v, "4096")) return 4096;
  return 1024;
}
void vcache_init(void) {
  if (G.started) return;
  const char *root = store_data_dir();
  if (!root || root[0] != '/' || strlen(root) >= sizeof G.root) return;
#ifdef SB_TPK
  if (!strcmp(root, "/tmp") || !strncmp(root, "/tmp/", 5)) return;
#endif
  strcpy(G.root, root);
  G.limit = vcache_limit(store_root_get("videoCache", "1024"));
  const char *cg = store_root_get("vcacheClearGen", "");
  if (!cg || !*cg || strlen(cg) >= sizeof G.clearGen) {
    gen_clear_id(G.clearGen);
    store_root_set("vcacheClearGen", G.clearGen);
    store_flush();
  } else {
    strcpy(G.clearGen, cg);
  }
  const char *mig = store_root_get("vcacheUsbMigrated", "");
  G.migrateLegacy = strcmp(mig ? mig : "", "1") != 0;
  G.migratedDone = 0;

  UsbDrive d;
  G.usbSeen = usb_serial();
  if (usb_drive(&d) && d.mnt[0] && strlen(d.mnt) < sizeof G.usbPath) {
    strcpy(G.usbPath, d.mnt);
    snprintf(G.usbId, sizeof G.usbId, "%s", d.id);
    G.usbWanted = 1;
  } else {
    G.usbPath[0] = 0;
    G.usbId[0] = 0;
    G.usbWanted = 0;
  }

  G.resumeStore = vcs_new(0);
  G.usbStore = vcs_new(1);
  if (!G.resumeStore || !G.usbStore) {
    vcs_free(G.resumeStore); vcs_free(G.usbStore);
    G.resumeStore = G.usbStore = NULL;
    return;
  }
  vcs_s_set_no_auto_checkpoint(G.resumeStore, 1);
  G.configure = 1; G.quit = 0; G.shuttingDown = 0;
  G.started = !pthread_create(&G.worker, NULL, work, NULL);
  if (!G.started) {
    vcs_free(G.resumeStore); vcs_free(G.usbStore);
    G.resumeStore = G.usbStore = NULL;
  }
}
void vcache_pump(void) {
  if (!G.started) return;
  pthread_mutex_lock(&mu);
  int doneMig = G.migratedDone;
  if (doneMig) G.migratedDone = 0;
  pthread_mutex_unlock(&mu);
  if (doneMig) {
    store_root_set("vcacheUsbMigrated", "1");
    store_flush();
  }
  unsigned ser = usb_serial();
  if (ser == G.usbSeen) return;
  G.usbSeen = ser;
  UsbDrive d;
  int has = usb_drive(&d) && d.mnt[0] && strlen(d.mnt) < sizeof G.usbPath;
  pthread_mutex_lock(&mu);
  int changed = has != G.usbWanted ||
                (has && (strcmp(d.mnt, G.usbPath) != 0 || strcmp(d.id, G.usbId) != 0));
  if (changed) {
    int hadUsb = G.usbWanted;
    if (has) {
      strcpy(G.usbPath, d.mnt);
      snprintf(G.usbId, sizeof G.usbId, "%s", d.id);
      G.usbWanted = 1;
      G.usbDirty = 1;
    } else {
      G.usbPath[0] = 0;
      G.usbId[0] = 0;
      G.usbWanted = 0;
      G.usbDirty = 1;
      G.usbReady = 0;
    }
    /* Unplugged or swapped mid-film: gracefully drop USB rolling cache so player
       reloads cleanly at the exact same position without freezing or erroring. */
    if ((!has || hadUsb) && G.active && G.active->usbActive && alive(G.active)) {
      G.active->usbLost = 1;
      fail_locked(G.active, VC_USB_LOST);
    }
    pthread_cond_broadcast(&cv);
  }
  pthread_mutex_unlock(&mu);
}
void vcache_close(void) {
  pthread_mutex_lock(&mu);
  Session *s = G.active; G.active = NULL;
  if (s) {
    s->stopped = 1;
    if (s->listener >= 0) shutdown(s->listener, SHUT_RDWR);
    for (int i = 0; i < CLIENTS; i++)
      if (s->client[i].fd >= 0) shutdown(s->client[i].fd, SHUT_RDWR);
    pthread_cond_broadcast(&cv);
  }
  pthread_mutex_unlock(&mu);
  if (s) release(s);
}
void vcache_shutdown(void) {
  if (!G.started) return;
  pthread_mutex_lock(&mu); G.shuttingDown = 1; pthread_mutex_unlock(&mu);
  vcache_close();
  pthread_mutex_lock(&mu); G.quit = 1; pthread_cond_broadcast(&cv); pthread_mutex_unlock(&mu);
  pthread_join(G.worker, NULL);
  pthread_mutex_lock(&mu);
  while (G.live) pthread_cond_wait(&cv, &mu);
  G.started = 0; G.shuttingDown = 0; G.ramBytes = 0;
  pthread_mutex_unlock(&mu);
  vcs_free(G.resumeStore); vcs_free(G.usbStore);
  G.resumeStore = G.usbStore = NULL;
}
void vcache_background(int behind) {
  pthread_mutex_lock(&mu);
  int b = !!behind;
  if (G.background != b) {
    G.background = b;
    if (!b && G.active) G.active->bgSnapDone = 0;
    pthread_cond_broadcast(&cv);
  }
  pthread_mutex_unlock(&mu);
}
void vcache_paused(int isPaused) {
  pthread_mutex_lock(&mu);
  Session *s = G.active;
  if (s && alive(s)) {
    if (isPaused) {
      if (s->pausedSince <= 0) { s->pausedSince = mono(); s->pauseSavedThisPause = 0; }
    } else {
      s->pausedSince = 0;
      s->pauseSavedThisPause = 0;
    }
  }
  pthread_mutex_unlock(&mu);
}
int vcache_ram_mb(void) {
  pthread_mutex_lock(&mu);
  long long b = G.ramBytes;
  pthread_mutex_unlock(&mu);
  return b > 0 ? (int)((b + MIB - 1) / MIB) : 0;
}
int vcache_ram_only(void) {
  pthread_mutex_lock(&mu);
  int r = G.active && G.active->info.ramOnly;
  pthread_mutex_unlock(&mu);
  return r;
}
void vcache_trim_memory(int level) {
  unsigned char *toFree[RAM_MAX_BLOCKS];
  int nf = 0;
  pthread_mutex_lock(&mu);
  Session *s = G.active;
  if (s && !s->usbActive) {
    double now = mono();
    if (s->ramCeiling <= 0 || s->ramCeiling > RAM_MAX_BLOCKS) s->ramCeiling = RAM_MAX_BLOCKS;
    int want = s->ramCeiling;
    if (level >= 3) {
      want = RAM_TRIM_LVL2;
    } else if (level == 2) {
      /* TV LowMemory signal: permanently step down this session's ceiling so it
         stops oscillating into Samsung's LowMemory watermark every 15-30 s. */
      if (s->ramCeiling > RAM_TRIM_LVL1) s->ramCeiling = RAM_TRIM_LVL1;
      else if (s->ramCeiling > RAM_TRIM_STEP) s->ramCeiling = RAM_TRIM_STEP;
      want = s->ramCeiling;
    } else if (level == 1) {
      want = s->ramCeiling < RAM_TRIM_LVL1 ? s->ramCeiling : RAM_TRIM_LVL1;
    }
    if (want < s->ramCapBlocks) {
      s->ramCapBlocks = want;
      s->ramTrimAt = now;
      nf = ram_detach_excess_locked(s, toFree);
    } else if (want > s->ramCapBlocks && now - s->ramTrimAt >= RAM_GROW_DELAY_S) {
      s->ramCapBlocks = want;
    }
  }
  pthread_mutex_unlock(&mu);
  ram_free_list(toFree, nf);
}
static void bump_clear_gen_main(void) {
  char next[32];
  gen_clear_id(next);
  store_root_set("vcacheClearGen", next);
  store_flush();
  pthread_mutex_lock(&mu);
  strcpy(G.clearGen, next);
  pthread_mutex_unlock(&mu);
}
void vcache_settings_changed(void) {
  int limit = vcache_limit(store_root_get("videoCache", "1024"));
  if (G.limit == limit) return;
  vcache_close();
  if (!limit) bump_clear_gen_main();
  pthread_mutex_lock(&mu);
  G.limit = limit; G.configure = 1;
  pthread_cond_broadcast(&cv); pthread_mutex_unlock(&mu);
}
void vcache_clear(int notify) {
  vcache_close();
  bump_clear_gen_main();
  pthread_mutex_lock(&mu);
  G.configure = G.purge = 1;
  if (notify) { G.notify = 1; G.result = G.started ? 0 : -1; }
  pthread_cond_broadcast(&cv); pthread_mutex_unlock(&mu);
}
int vcache_clear_result(void) {
  pthread_mutex_lock(&mu); int result = G.result; G.result = 0; pthread_mutex_unlock(&mu);
  return result;
}
static VcsHash source_scope(const Stream *st, const char *id, const char *vid, Session *s) {
  const char *account = sb_user_id(), *profile = profiles_active(), *addon = sb_stream_transport(st->addon);
  if (s) {
    s->persist = account && *account && profile && *profile && addon && *addon && id && *id && vid && *vid;
    s->provider = vc_torbox(st->url) || vc_torbox(addon);
  }
  const char *scope[] = {account, profile, addon, st->addon, id, vid, st->filename, st->hdrs,
                         st->filename[0] ? "" : st->url};
  return fields(scope, sizeof scope / sizeof scope[0]);
}
int vcache_current(const VcacheUrls *urls, const Stream *st, const char *id, const char *vid) {
  VcsHash key = source_scope(st, id, vid, NULL);
  return equal(&key, &urls->scope);
}
int vcache_has_saved(const Stream *st, const char *id, const char *vid) {
  if (!G.started || !st || !st->url[0] || st->p2p || st->rhdrs[0] || !vc_eligible(st->url, st->hdrs))
    return 0;
  pthread_mutex_lock(&mu);
  int useRes = G.resumeReady && G.resumeStore;
  int useUsb = G.usbReady && G.usbStore;
  VcsStore *rs = G.resumeStore, *us = G.usbStore;
  pthread_mutex_unlock(&mu);
  if (!useRes && !useUsb) return 0;
  VcsHash scope = source_scope(st, id, vid, NULL);
  if (useRes && vcs_s_has_saved(rs, &scope)) return 1;
  if (useUsb && vcs_s_has_saved(us, &scope)) return 1;
  return 0;
}
void vcache_set_bg_renew(int on) {
  pthread_mutex_lock(&mu);
  G.bgRenewEnabled = !!on;
  pthread_mutex_unlock(&mu);
}
int vcache_renew_supply(const VcacheUrls *urls, const Stream *st, const char *id, const char *vid) {
  if (!urls || !st || !id || !vid) return 0;
  if (!vcache_current(urls, st, id, vid)) return 0;
  pthread_mutex_lock(&mu);
  Session *s = G.active;
  int ok = s && alive(s) && s->renewState == VC_RENEW_NEEDED &&
           equal(&s->scope, &urls->scope) &&
           s->play[0] && strstr(urls->play, s->play) != NULL &&
           vc_renew_stream_ok(s->filename, s->url, st->filename, st->url, st->hdrs, st->rhdrs, st->p2p);
  if (ok) {
    snprintf(s->renewUrl, sizeof s->renewUrl, "%s", st->url);
    s->renewRequest = digest(s->renewUrl, strlen(s->renewUrl));
    s->renewState = VC_RENEW_READY;
    pthread_cond_broadcast(&cv);
  }
  pthread_mutex_unlock(&mu);
  return ok;
}
void vcache_renew_fail(void) {
  pthread_mutex_lock(&mu);
  Session *s = G.active;
  if (s && s->renewState == VC_RENEW_NEEDED) {
    s->renewState = VC_RENEW_FAILED;
    s->info.renewing = 0;
    pthread_cond_broadcast(&cv);
  }
  pthread_mutex_unlock(&mu);
}
int vcache_open(const Stream *st, const char *id, const char *vid, double resume, VcacheUrls *out) {
  vcache_close();
  memset(out, 0, sizeof *out);
  if (!G.started || !st || st->p2p || st->rhdrs[0] || !vc_eligible(st->url, st->hdrs)) return 0;
  pthread_mutex_lock(&mu);
  int busy = G.live >= 3;
  pthread_mutex_unlock(&mu);
  if (busy) return 0;
  Session *s = calloc(1, sizeof *s);
  if (!s) return 0;
  s->serial = ++G.serial; if (!s->serial) s->serial = ++G.serial;
  s->addonSize = (st->size > 0 && st->size <= (double)(1LL << 54)) ? (long long)st->size : 0;
  s->resume = resume; s->want = s->mark = s->ms = s->hint = s->hintLast = s->lastSnapMs = -1;
  s->begin = mono();
  s->ramCapBlocks = s->ramCeiling = RAM_MAX_BLOCKS;
  strcpy(s->url, st->url); strcpy(s->headers, st->hdrs);
  snprintf(s->filename, sizeof s->filename, "%s", st->filename);
  s->format = vc_format(st->filename); if (!s->format) s->format = vc_format(s->url);
  out->scope = s->scope = source_scope(st, id, vid, s);
  s->request = digest(s->url, strlen(s->url));
  for (int i = 0; i < CLIENTS; i++) s->client[i].fd = -1;
  if (!listener_open(s, out)) { free(s); return 0; }
  pthread_mutex_lock(&mu);
  s->refs = 2; G.active = s; G.live++;
  if (!spawn(serve, s)) {
    close(s->listener); free(s); G.active = NULL; G.live--;
    memset(out, 0, sizeof *out); pthread_mutex_unlock(&mu); return 0;
  }
  pthread_cond_broadcast(&cv); pthread_mutex_unlock(&mu); return 1;
}
int vcache_tap_set(const HpTapOps *ops, void *ud) {
  if (!ud || !ops || !ops->open || !ops->feed || !ops->close || !ops->ref) return 0;
  ops->ref(ud, 1);
  pthread_mutex_lock(&mu);
  Session *s = G.active;
  int ok = s && alive(s) && !s->tap.open;
  if (ok) { s->tap = *ops; s->tapUser = ud; }
  pthread_mutex_unlock(&mu);
  if (!ok) ops->ref(ud, -1);
  return ok;
}
int vcache_prefetch(long long byte, double hold) {
  if (pthread_mutex_trylock(&mu)) return 0;
  Session *s = G.active;
  if (s && alive(s) && s->info.ready && s->verified) {
    double now = mono();
    if (s->hint >= 0 && now >= s->hintUntil) { s->hint = -1; s->hintLast = -1; s->hintFull = 0; }
    else if (s->hint < 0 && s->hintLast >= 0 && now >= s->hintUntil) s->hintLast = -1;
    if (byte < 0 || byte >= s->size) {
      s->hintLast = -1;
      if (s->hint >= 0) { s->hint = -1; s->hintFull = 0; if (s->hintFetching) s->change++; pthread_cond_broadcast(&cv); }
    } else if (now < s->hintBackoffUntil) {
      /* Global hint backoff after 429/5xx: pause all prefetch hints until it clears. */
    } else if (byte != s->hintLast) {
      s->hint = s->hintLast = byte; s->hintAt = now; s->hintFull = 0; s->hintSeq = s->seq; s->change++;
      s->hintUntil = now + (hold > 0 && hold < 10 ? hold : 2.5);
      pthread_cond_broadcast(&cv);
    } else if (s->hint >= 0) s->hintUntil = now + (hold > 0 && hold < 10 ? hold : 2.5);
  }
  pthread_mutex_unlock(&mu);
  return 1;
}
void vcache_position(double seconds, long long keyframe, int exact) {
  if (!(seconds >= 0 && seconds < 1e8)) return;
  pthread_mutex_lock(&mu);
  Session *s = G.active;
  if (s && alive(s) && s->info.ready) {
    long long ms = (long long)(seconds * 1000);
    s->lastAdvance = s->ms >= 0 && ms > s->ms && ms - s->ms < 5000 ? mono() : 0;
    s->ms = ms;
    if (keyframe >= 0 && keyframe < s->size) {
      s->mark = keyframe;
      s->markExact = !!exact;
    } else {
      s->markExact = 0;
    }
    pthread_cond_broadcast(&cv);
  }
  pthread_mutex_unlock(&mu);
}
int vcache_stats(VcacheStats *out) {
  pthread_mutex_lock(&mu);
  int active = G.active != NULL;
  if (active) {
    *out = G.active->info;
    if (mono() - G.active->lastData > 2) out->mbps = 0;
  } else memset(out, 0, sizeof *out);
  pthread_mutex_unlock(&mu);
  return active;
}
