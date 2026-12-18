/* Single-file HTTP(S) video for the Tizen player. One producer owns the
   rolling download. Loopback readers share completed blocks and the current
   in-memory block. Two independent lanes serve bounded metadata misses.
   The drawing thread only changes intent or copies a small snapshot. */
#include "core/vcache.h"
#include "core/vcrange.h"
#include "core/net.h"
#include "core/profiles.h"
#include "core/store.h"
#include "sha256.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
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
#define GET_WINDOW (32 * MIB)
#define DIRECT_MAX 8192
#define PROBE_TIME 25
#define READ_TIME 20
#define RECHECK_AFTER 240  /* leave a minute of the 5-minute TorBox window */

enum { TRANSIENT, STRONG, TORBOX };
typedef struct Session Session;
typedef struct {
  Session *s;
  int fd, primary, waiting;
  unsigned seq;
} Client;
typedef struct { NetPipe *net; int busy; } Lane;
struct Session {
  /* Immutable after publication. */
  unsigned serial;
  char url[SB_URL_MAX], headers[512], play[96], read[96];
  VcsHash scope, request;
  int persist, provider, format;
  double resume;
  /* Protected by mu, including publication and ownership of temp bytes.
     No disk, HTTP, blocking send or join while holding mu. */
  int refs, stopped, listener, serving, verified, discard;
  Client client[CLIENTS];
  Lane lane[LANES];
  char direct[DIRECT_MAX], etag[256], modified[96];
  VcacheStats info;
  unsigned seq, leader, change;
  long long size, want, cursor, mark, ms, tempStart, next, fetching;
  unsigned char *temp;
  int tempLen, startupBlocks;
  double begin, lastAdvance;
  int64_t recheckAt;
};
static int spawn(void *(*entry)(void *), void *ud);
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static struct {
  Session *active;
  pthread_t worker;
  int started, quit, background, live, limit, configure, purge, notify, result, available;
  unsigned serial;
  char root[1024];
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
static void fail_locked(Session *s, int reason) {
  if (alive(s)) {
    s->info.error = reason;
    if (reason == VC_CHANGED) s->discard = 1;
    fprintf(stderr, "[vcache] bypass %d\n", reason);
    pthread_cond_broadcast(&cv);
  }
}
static void fail_session(Session *s, int reason) {
  pthread_mutex_lock(&mu); fail_locked(s, reason); pthread_mutex_unlock(&mu);
}
static void release(Session *s) {
  pthread_mutex_lock(&mu);
  int last = --s->refs == 0;
  pthread_mutex_unlock(&mu);
  if (!last) return;
  for (int i = 0; i < LANES; i++) net_pipe_free(s->lane[i].net);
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

/* Network exchange. Check the final response's exact interval and identity
   before making any body bytes visible. A short response can be retried at
   the next unwritten byte without duplicating data. */
typedef struct {
  Session *s;
  NetPipe *net;
  char *direct; /* a speculative check must never retarget the producer */
  unsigned change;
  double deadline; /* zero for the normal open */
} Check;
typedef struct {
  Session *s;
  VcReply reply;
  long long from, end, pos;
  unsigned change;
  Check *probe;
  int producer, checked, invalid, pivot, interrupted;
  unsigned char *out;
  double at, last;
} Transfer;

static void snapshot(Session *s) {
  pthread_mutex_lock(&mu);
  long long at = s->mark >= 0 ? s->mark : s->cursor;
  long long ms = s->ms, cursor = s->cursor;
  pthread_mutex_unlock(&mu);
  if (at < 0) at = 0;
  vcs_focus(s->serial, cursor);
  if (ms >= 0) vcs_mark(s->serial, at, ms);
  VcsWindow w; vcs_window(s->serial, at, &w);
  pthread_mutex_lock(&mu);
  s->info.window = w;
  pthread_mutex_unlock(&mu);
}
static int commit(Session *s) {
  /* The producer alone writes temp. Readers copy under mu until the block
     is visible through the on-disk index. */
  pthread_mutex_lock(&mu);
  long long pos = s->tempStart; int n = s->tempLen;
  pthread_mutex_unlock(&mu);
  if (!n) return 1;
  if (!vcs_put(s->serial, pos, s->temp, n, 0)) { fail_session(s, VC_BYPASS); return 0; }
  pthread_mutex_lock(&mu);
  s->tempStart += n; s->tempLen = 0; pthread_cond_broadcast(&cv);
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
    if (s->info.waiting || !s->verified) pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    if (full && !commit(s)) return 0;
    p += take; n -= (size_t)take;
  }
  return 1;
}
static void on_header(const char *line, void *ud) {
  Transfer *x = ud; vc_header(line, &x->reply);
}
static int yield_check(Check *p) { /* under mu */
  return p && p->deadline && (G.background || p->s->change != p->change ||
         mono() - p->s->lastAdvance >= 3 || p->s->want >= 0 ||
         p->s->info.waiting || mono() >= p->deadline);
}
static int on_data(const unsigned char *p, size_t n, void *ud) {
  Transfer *x = ud; Session *s = x->s;
  double now = mono();
  pthread_mutex_lock(&mu);
  int stop = !alive(s);
  if (x->producer && (G.background || x->change != s->change)) x->pivot = 1;
  if ((!x->producer && !x->probe && G.background) || yield_check(x->probe)) x->interrupted = 1;
  pthread_mutex_unlock(&mu);
  if (stop || x->pivot || x->interrupted || now - x->last > 15 || (x->probe && now - x->at > PROBE_TIME)) return 0;
  if (!p || !n) return 1;
  VcReply *r = &x->reply;
  if (r->code >= 300 && r->code < 400) return 1;
  if (!x->checked) {
    x->checked = 1;
    if (!vc_reply_ok(r, x->from, x->end)) {
      if (r->code == 200 || r->code == 206 || r->code == 416) x->invalid = 1;
      return 0;
    }
    if (!x->probe && (r->total != s->size || strcmp(r->etag, s->etag) ||
        (!s->etag[0] && strcmp(r->modified, s->modified)))) { x->invalid = 1; return 0; }
    if ((!x->probe || x->probe->deadline) && (r->revalidate || (r->maxAge && r->maxAge < 300)))
      vcs_restrict(s->serial, r->maxAge > 0 && r->maxAge < 300 ? (long long)time(NULL) + r->maxAge : 0,
                   r->revalidate);
  }
  if ((long long)n > r->end - x->pos) { x->invalid = 1; return 0; }
  if (x->producer) {
    if (!append(s, p, n)) return 0;
  } else memcpy(x->out + (size_t)(x->pos - x->from), p, n);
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
    int direct = !pass && resolved[0] && strcmp(resolved, s->url);
    strcpy(target, direct ? resolved : s->url);
    int stop = !alive(s) || yield_check(x->probe);
    pthread_mutex_unlock(&mu);
    if (stop) return 0;
    memset(&x->reply, 0, sizeof x->reply); x->invalid = x->checked = 0;
    x->pos = x->from; x->at = x->last = mono();
    int code = net_pipe_run(net, target, headers, on_header, on_data, x, effective, sizeof effective);
    VcReply *r = &x->reply;
    if (x->pivot || x->interrupted) return 0;
    int redirected = effective[0] && strcmp(effective, target);
    if (!pass && !(x->probe && x->probe->deadline) && x->pos == x->from &&
        ((direct && (!r->code || r->code == 200)) || ((direct || redirected) && expired(r->code)))) {
      /* A new CDN target without a strong validator needs a full identity
         check. Restart through the player instead of joining by size. */
      if (!x->probe && !s->etag[0]) return expired(r->code) ? -VC_EXPIRED : -VC_BYPASS;
      pthread_mutex_lock(&mu);
      if (!strcmp(target, resolved) || !strcmp(effective, resolved)) resolved[0] = 0;
      pthread_mutex_unlock(&mu);
      continue; /* one fresh resolution through the addon's original link */
    }
    if (expired(r->code)) return -VC_EXPIRED;
    if (x->invalid || r->code == 416 || r->code == 200 || r->noStore) return -VC_CHANGED;
    if (code != 206 || !x->checked || x->pos != r->end) return 0;
    if (effective[0] && vc_eligible(effective, NULL)) {
      pthread_mutex_lock(&mu); strcpy(resolved, effective); pthread_mutex_unlock(&mu);
    }
    return 1;
  }
  return 0;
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
static void publish(Session *s, const VcsFile *f, int restored) {
  long long end, ahead = 0;
  if (restored && f->positionMs > 0 && f->bookmark >= 0 && f->bookmark < f->size)
    ahead = vcs_gap(s->serial, f->bookmark, &end) - f->bookmark;
  pthread_mutex_lock(&mu);
  s->size = f->size;
  if (f->format) s->format = f->format;
  if (restored && s->resume > 0 && f->positionMs > 0 && fabs(f->positionMs / 1000.0 - s->resume) < 10) {
    s->cursor = s->mark = f->bookmark; s->ms = f->positionMs;
  }
  s->info.restored = restored; s->info.ready = 1;
  s->info.readyMs = (float)((mono() - s->begin) * 1000);
  s->info.bookmarkMs = restored ? f->positionMs : 0;
  s->info.retainedAhead = ahead;
  pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
}
/* If a gateway supplies no strong ETag, also compare actual media at the
   bookmark when available. Equal-sized cuts may share a head and credits.
   Local reads on a fresh hit can proceed while this small check runs. */
static int check_bookmark(Check *check, VcsFile *f, const char *modified) {
  if (f->bookmark < SAMPLE || f->bookmark >= f->size - SAMPLE) return check->deadline ? -VC_BYPASS : 1;
  unsigned char *p = malloc(2 * SAMPLE);
  if (!p) return -VC_BYPASS;
  int n = vcs_read(check->s->serial, f->bookmark, p, SAMPLE);
  int r = check->deadline ? -VC_BYPASS : 1;
  if (n) {
    Transfer t;
    r = probe(check, &t, f->bookmark, f->bookmark + n, p + SAMPLE);
    if (r == 1 && (t.reply.total != f->size || t.reply.etag[0] ||
                   strcmp(t.reply.modified, modified) || memcmp(p, p + SAMPLE, (size_t)n))) r = -VC_CHANGED;
    if (t.reply.revalidate) { f->revalidate = 1; f->freshUntil = 0; }
    if (t.reply.maxAge && t.reply.maxAge < 300 && f->checked + t.reply.maxAge < f->freshUntil)
      f->freshUntil = f->checked + t.reply.maxAge;
  }
  free(p);
  return r ? r : -VC_BYPASS;
}
/* Initial opens and optional refreshes use identical representation checks. */
static int identify(Check *check, unsigned char *head, Transfer *opening, VcsFile *file) {
  Session *s = check->s;
  VcsFile f = {0};
  Transfer x;
  int r = probe(check, &x, 0, SAMPLE, head);
  if (r != 1) return r ? r : -VC_BYPASS;
  if (x.pos < 8 || !memcmp(head, "#EXTM3U", 7)) return -VC_CHANGED;
  f.scope = s->scope; f.request = s->request; f.size = x.reply.total;
  f.format = x.reply.format ? x.reply.format : s->format;
  if (!f.format && x.pos >= 12 && !memcmp(head + 4, "ftyp", 4)) f.format = VC_MP4;
  if (!f.format && !memcmp(head, "\x1a\x45\xdf\xa3", 4)) f.format = VC_MKV;
  f.prefix = digest(head, (size_t)x.pos);
  f.checked = time(NULL); f.revalidate = x.reply.revalidate;
  int provider = s->provider || vc_torbox(check->direct);
  long long age = x.reply.maxAge;
  if (s->persist && x.reply.etag[0]) {
    f.kind = STRONG;
    f.validator = digest(x.reply.etag, strlen(x.reply.etag));
  } else if (s->persist && provider && f.size > 2 * SAMPLE) {
    /* Some TorBox gateways omit ETags. Bind to the exact private source,
       total size, first and last 64 KiB, and any modification stamp. Never
       carry that weaker match across a different request URL. */
    unsigned char *tail = malloc(SAMPLE);
    if (!tail) return -VC_BYPASS;
    Transfer t; r = probe(check, &t, f.size - SAMPLE, f.size, tail);
    if (r != 1 || t.reply.total != f.size || strcmp(t.reply.modified, x.reply.modified) || t.reply.etag[0]) {
      free(tail); return r < 0 ? r : -VC_BYPASS;
    }
    SHA256_CTX h; sha256_init(&h); sha256_update(&h, tail, SAMPLE);
    sha256_update(&h, (const unsigned char *)x.reply.modified, strlen(x.reply.modified));
    sha256_final(&h, f.validator.b); f.kind = TORBOX; free(tail);
    f.revalidate |= t.reply.revalidate;
    if (t.reply.maxAge && (!age || t.reply.maxAge < age)) age = t.reply.maxAge;
  }
  /* A five-minute private reuse window at most, shorter when specified.
     For ordinary HTTP sources require explicit origin freshness. */
  if ((!age && provider) || age > 300) age = 300;
  f.freshUntil = !f.revalidate && f.kind ? f.checked + age : 0;
  *opening = x; *file = f;
  return 1;
}
static int matches(const VcsFile *a, const VcsFile *b) {
  return a->kind && a->kind == b->kind && a->size == b->size &&
         equal(&a->validator, &b->validator) && equal(&a->prefix, &b->prefix);
}
/* An unexpired, exact, private cache hit may supply the first bytes while
   the original URL is checked. Misses wait for verification. In particular
   we never splice a changed response onto a cached prefix. */
static int prepare(Session *s, NetPipe *net) {
  VcsFile old = {0}, f = {0};
  int hit = vcs_lookup(&s->scope, &s->request, &old);
  if (hit < 0) return -VC_BYPASS;
  int64_t now = time(NULL);
  int fast = hit == 2 && s->persist && s->resume > 0 && old.checked <= now &&
             old.freshUntil > now && !old.revalidate;
  if (fast) {
    if (!vcs_begin(s->serial, &old, 1)) return -VC_BYPASS;
    publish(s, &old, 1);
    snapshot(s);
  }
  Check check = {.s=s, .net=net, .direct=s->direct};
  Transfer x;
  int r = identify(&check, s->temp, &x, &f);
  if (r != 1) return r;
  int reuse = hit && matches(&f, &old) && (hit == 2 || f.kind == STRONG);
  if (fast && !reuse) return -VC_CHANGED;
  if (reuse) { f.bookmark = old.bookmark; f.positionMs = old.positionMs; }
  if (!fast) {
    VcsFile initial = f;
    /* An interrupted bookmark check must never extend an old hit's
       permission to supply bytes before validation on the next open. */
    if (reuse && f.kind == TORBOX) { initial.freshUntil = 0; initial.revalidate = 1; }
    if (!vcs_begin(s->serial, &initial, reuse)) return -VC_BYPASS;
  }
  if (reuse && f.kind == TORBOX) {
    r = check_bookmark(&check, &f, x.reply.modified);
    if (r != 1) return r;
  }
  if (reuse) vcs_freshness(s->serial, f.checked, f.freshUntil, f.revalidate);
  if (!fast) publish(s, &f, reuse);
  pthread_mutex_lock(&mu);
  if (f.freshUntil == f.checked + 300 && (s->provider || vc_torbox(s->direct)))
    s->recheckAt = f.checked + RECHECK_AFTER;
  strcpy(s->etag, x.reply.etag); strcpy(s->modified, x.reply.modified);
  s->tempStart = 0; s->tempLen = (int)x.pos; s->next = x.pos;
  s->verified = 1; pthread_cond_broadcast(&cv);
  pthread_mutex_unlock(&mu);
  snapshot(s);
  fprintf(stderr, "[vcache] %s, %lld MiB available\n", reuse ? "retained file verified" : "progressive read",
          s->info.window.capacity / MIB);
  return 1;
}

/* A film can outlast the private reuse window many times over. Recheck
   only an actively watched TorBox file with the full window and retained
   headroom. One independent connection, no writes to the producer's URL,
   data or cursor. Never extend freshness based on playback time alone. */
static void *recheck_file(void *arg) {
  Session *s = arg;
  char direct[DIRECT_MAX] = "";
  Check check = {.s=s, .direct=direct, .deadline=mono() + 6};
  VcsFile old, file;
  Transfer x;
  pthread_mutex_lock(&mu);
  check.change = s->change;
  long long bookmark = s->mark; /* the last presented frame may be newer than the index */
  int run = alive(s) && !yield_check(&check);
  pthread_mutex_unlock(&mu);
  if (run && vcs_recheck_file(s->serial, &old)) {
    unsigned char *head = malloc(SAMPLE);
    check.net = net_pipe_new();
    int r = head && check.net ? identify(&check, head, &x, &file) : -VC_BYPASS;
    if (r == 1 && !matches(&file, &old)) r = -VC_CHANGED;
    if (r == 1 && file.kind == TORBOX) {
      file.bookmark = bookmark;
      r = check_bookmark(&check, &file, x.reply.modified);
    }
    free(head);
    net_pipe_free(check.net);
    pthread_mutex_lock(&mu);
    int full = r == 1 && !file.revalidate && file.freshUntil == file.checked + 300;
    int ok = full && alive(s) && !yield_check(&check) && file.checked > old.checked;
    if (ok) s->recheckAt = file.checked + RECHECK_AFTER;
    /* Transient failure or preemption leaves the old expiry intact.
       Give the next interval a chance without retrying on a busy link. */
    else if (r == -VC_BYPASS && alive(s)) s->recheckAt = time(NULL) + RECHECK_AFTER;
    if (r == -VC_CHANGED) s->discard = 1;
    pthread_mutex_unlock(&mu);
    if (ok) vcs_freshness(s->serial, file.checked, file.freshUntil, 0);
    else if ((r == 1 && !full) || r == -VC_CHANGED || r == -VC_EXPIRED)
      vcs_restrict(s->serial, 0, 1);
  }
  pthread_mutex_lock(&mu);
  s->info.rechecking = 0;
  pthread_mutex_unlock(&mu);
  release(s);
  return NULL;
}

/* A player miss preempts speculative read-ahead. A probe on the other
   endpoint never moves this cursor. Retention follows the presented
   keyframe, which may trail Samsung's last HTTP read by many seconds. */
static void produce(Session *s) {
  NetPipe *net = net_pipe_new();
  s->temp = malloc(VCS_BLOCK);
  int r = net && s->temp ? prepare(s, net) : -VC_BYPASS;
  if (r != 1) fail_session(s, -r);
  int failures = 0;
  long long through = 0, previous = 0;
  while (r == 1) {
    pthread_mutex_lock(&mu);
    while (alive(s) && G.background) pthread_cond_wait(&cv, &mu);
    if (!alive(s)) { pthread_mutex_unlock(&mu); break; }
    if (s->recheckAt && time(NULL) >= s->recheckAt && s->lastAdvance > 0 &&
        mono() - s->lastAdvance < 3 && !s->info.waiting && s->want < 0 &&
        s->info.window.ahead >= VCS_BLOCK) {
      s->recheckAt = 0;
      s->refs++;
      s->info.rechecking = spawn(recheck_file, s);
      if (!s->info.rechecking) s->refs--;
    }
    long long focus = s->want >= 0 ? s->want : s->cursor;
    long long actual = s->mark >= 0 ? s->mark : s->cursor;
    long long capacity = s->info.window.capacity;
    unsigned change = s->change;
    int demand = s->want >= 0;
    if (demand) s->want = -1;
    long long tempStart = s->tempStart, tempEnd = tempStart + s->tempLen;
    pthread_mutex_unlock(&mu);
    snapshot(s);
    /* A partially filled or pressured pool may evict its own speculative
       blocks. Do not chase those holes forever while the clock is still.
       An actual miss or backwards read always gets a fresh lookup. */
    if (demand || focus < previous || focus > through) through = focus;
    previous = focus;
    long long end, gap = vcs_gap(s->serial, through, &end);
    if (gap >= tempStart && gap < tempEnd) gap = vcs_gap(s->serial, tempEnd, &end);
    /* A demand read may run ahead of the reported clock or follow a seek
       while it is still settling. Bound even a speculative GET to 32 MiB. */
    long long budget = capacity * 7 / 10;
    long long goal = actual + budget;
    if (focus < actual - capacity / 5 || focus > actual + budget) goal = focus + 8 * MIB;
    if (demand && goal < focus + VCS_BLOCK) goal = focus + VCS_BLOCK;
    /* Fill whole blocks as the clock advances. Otherwise a slow stream
       creates one tiny file per tick, exhausting the pool while mostly
       empty. Gaps ending at another block and EOF can still be partial. */
    if (end > goal) {
      long long base = gap == tempEnd ? tempStart : gap;
      long long top = goal > base ? base + (goal - base) / VCS_BLOCK * VCS_BLOCK : base;
      if (top <= gap && focus == gap) top = base + VCS_BLOCK;
      if (end > top) end = top;
    }
    if (end > gap + GET_WINDOW) end = gap + GET_WINDOW;
    if (gap >= end) {
      if (!commit(s)) break;
      pthread_mutex_lock(&mu);
      if (alive(s) && s->change == change && s->want < 0) wait_ms(500);
      pthread_mutex_unlock(&mu);
      continue;
    }
    if (gap != tempEnd && !commit(s)) break;
    pthread_mutex_lock(&mu);
    if (s->change != change || G.background || !alive(s)) { pthread_mutex_unlock(&mu); continue; }
    if (!s->tempLen) s->tempStart = gap;
    s->next = gap; s->fetching = end;
    pthread_mutex_unlock(&mu);
    Transfer tx = {.s=s, .producer=1, .change=change, .from=gap, .end=end};
    int rc = fetch(net, &tx);
    if (rc == 1) through = tx.pos;
    pthread_mutex_lock(&mu);
    s->fetching = 0;
    if (tx.pivot || rc == 1) failures = 0;
    else if (alive(s)) {
      if (rc < 0 || ++failures > 2) fail_locked(s, rc < 0 ? -rc : VC_BYPASS);
      else {
        if (s->want < 0) s->want = tx.pos;
        wait_ms(tx.reply.code == 429 || tx.reply.code >= 500 ? 900 : 150);
      }
    }
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
  }
  pthread_mutex_lock(&mu);
  int discard = s->discard || r == -VC_CHANGED;
  int expiredLink = s->info.error == VC_EXPIRED || r == -VC_EXPIRED;
  pthread_mutex_unlock(&mu);
  if (!discard && s->tempLen) commit(s);
  snapshot(s);
  if (expiredLink) vcs_freshness(s->serial, 0, 0, 1);
  if (!vcs_end(s->serial, discard)) fprintf(stderr, "[vcache] checkpoint failed\n");
  if (r == -VC_CHANGED || r == -VC_EXPIRED) vcs_invalidate(&s->scope, &s->request, discard);
  net_pipe_free(net);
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
/* Read through the small in-flight block as soon as bytes arrive. The
   producer keeps that block visible until its disk commit has completed. */
static int local(Session *s, long long pos, unsigned char *p, int n) {
  int got = 0;
  pthread_mutex_lock(&mu);
  if (s->tempLen && pos >= s->tempStart && pos < s->tempStart + s->tempLen) {
    int off = (int)(pos - s->tempStart); got = s->tempLen - off;
    if (got > n) got = n;
    memcpy(p, s->temp + off, (size_t)got);
  }
  pthread_mutex_unlock(&mu);
  return got ? got : vcs_read(s->serial, pos, p, n);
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
/* Return bytes, zero on failure, or -1 for an independent bounded miss. */
static int read_at(Client *c, long long pos, unsigned char *buf, int len) {
  Session *s = c->s;
  double began = mono();
  int result = 0;
  for (;;) {
    int n = local(s, pos, buf, len);
    double elapsed = mono() - began;
    pthread_mutex_lock(&mu);
    if (!alive(s)) { pthread_mutex_unlock(&mu); break; }
    int leader = c->primary && c->seq == s->leader;
    if (n) {
      if (leader) {
        if (!s->info.firstReadMs) s->info.firstReadMs = (float)(elapsed * 1000);
        s->cursor = pos + n;
      }
      result = n;
      pthread_mutex_unlock(&mu); break;
    }
    if (elapsed > READ_TIME) {
      if (leader && !G.background) fail_locked(s, VC_BYPASS);
      pthread_mutex_unlock(&mu); break;
    }
    if (leader) waiting(c, 1);
    if (s->verified && !G.background) {
      int near = pos >= s->next && pos < s->fetching && pos - s->next < VCS_BLOCK;
      if (leader) {
        if (!near && s->want != pos && !(pos >= s->tempStart && pos < s->tempStart + s->tempLen)) {
          s->want = pos; s->cursor = pos; s->change++;
          pthread_cond_broadcast(&cv);
        }
      } else if (!near || elapsed > 0.4) {
        result = -1; pthread_mutex_unlock(&mu); break;
      }
    }
    wait_ms(120);
    pthread_mutex_unlock(&mu);
    if (disconnected(c->fd)) break;
  }
  pthread_mutex_lock(&mu); waiting(c, 0); pthread_mutex_unlock(&mu);
  return result;
}

/* Metadata, subtitles, tail reads, and seek thumbnails. A bounded miss
   never takes over the producer. Keep a few startup reads (moov/cues at
   arbitrary offsets) but don't let random preview probes fill the pool. */
static int side_read(Client *c, long long pos, unsigned char *p, int n) {
  Session *s = c->s;
  Lane *lane = NULL;
  double start = mono();
  pthread_mutex_lock(&mu);
  while (alive(s) && s->verified && !G.background && mono() - start < 8) {
    for (int i = 0; i < LANES; i++) if (!s->lane[i].busy) { lane = &s->lane[i]; break; }
    if (lane) { lane->busy = 1; break; }
    wait_ms(150);
  }
  pthread_mutex_unlock(&mu);
  if (!lane) return 0;
  int got = local(s, pos, p, n);
  if (!got) {
    long long end;
    long long gap = vcs_gap(s->serial, pos, &end);
    if (gap == pos && end > pos && end - pos < n) n = (int)(end - pos);
    if (!lane->net) lane->net = net_pipe_new();
    Transfer x = {.s=s, .from=pos, .end=pos+n, .out=p};
    int rc = lane->net ? fetch(lane->net, &x) : 0;
    if (rc == 1) {
      got = n;
      pthread_mutex_lock(&mu);
      int structural = pos < 4 * MIB || pos + n > s->size - 2 * MIB;
      int save = alive(s) && s->startupBlocks < 12 && (structural || mono() - s->begin < 12);
      if (save) s->startupBlocks++;
      pthread_mutex_unlock(&mu);
      if (save) vcs_put(s->serial, pos, p, n, 1);
    } else if (rc == -VC_CHANGED || (c->primary && rc < 0)) fail_session(s, -rc);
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
  /* Suffix reads for MP4 metadata and tiny size checks don't take the
     lead. All other player ranges can seek, including bounded requests. */
  int tail = size > 8 * MIB && pos >= size - 2 * MIB;
  pthread_mutex_lock(&mu);
  c->primary = player && end - pos > 1 && !tail;
  if (c->primary) {
    c->seq = ++s->seq; s->leader = c->seq;
    s->cursor = pos; pthread_cond_broadcast(&cv);
  }
  pthread_mutex_unlock(&mu);
  unsigned char *p = malloc(SEND_SIZE);
  if (!p) { status(fd, 503, "Unavailable", 0); return; }
  int sent = 0;
  while (pos < end) {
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
    pos += got;
    pthread_mutex_lock(&mu);
    int stop = !alive(s) || (c->primary && c->seq != s->leader && end - pos > GET_WINDOW);
    pthread_mutex_unlock(&mu);
    if (stop) break;
  }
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

/* One application worker serializes all changes of owner, capacity and
   account. Back merely cancels clients. The next open waits here for any
   final block/index, with no large copy or network wait on the UI thread. */
static void *work(void *arg) {
  (void)arg;
  pthread_mutex_lock(&mu);
  for (;;) {
    if (G.configure) {
      int limit = G.limit, purge = G.purge, notify = G.notify;
      G.configure = G.purge = G.notify = 0;
      pthread_mutex_unlock(&mu);
      int ok = vcs_configure(G.root, limit, purge);
      pthread_mutex_lock(&mu);
      G.available = ok && limit;
      if (notify) G.result = ok ? 1 : -1;
      continue;
    }
    if (G.quit) break;
    Session *s = G.active;
    if (!s || s->serving) { pthread_cond_wait(&cv, &mu); continue; }
    s->serving = 1;
    if (!G.available) { fail_locked(s, VC_BYPASS); continue; }
    s->refs++;
    pthread_mutex_unlock(&mu);
    produce(s);
    release(s);
    pthread_mutex_lock(&mu);
  }
  pthread_mutex_unlock(&mu); return NULL;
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
  if (!strcmp(root, "/tmp") || !strncmp(root, "/tmp/", 5)) return; /* platform fallback */
#endif
  strcpy(G.root, root);
  G.limit = vcache_limit(store_root_get("videoCache", "1024"));
  G.configure = 1; G.quit = 0;
  G.started = !pthread_create(&G.worker, NULL, work, NULL);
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
  vcache_close();
  pthread_mutex_lock(&mu); G.quit = 1; pthread_cond_broadcast(&cv); pthread_mutex_unlock(&mu);
  pthread_join(G.worker, NULL);
  pthread_mutex_lock(&mu);
  while (G.live) pthread_cond_wait(&cv, &mu);
  G.started = 0; pthread_mutex_unlock(&mu);
}
void vcache_background(int behind) {
  pthread_mutex_lock(&mu);
  if (G.background != !!behind) { G.background = !!behind; pthread_cond_broadcast(&cv); }
  pthread_mutex_unlock(&mu);
}
void vcache_settings_changed(void) {
  int limit = vcache_limit(store_root_get("videoCache", "1024"));
  if (G.limit == limit) return;
  vcache_close();
  pthread_mutex_lock(&mu);
  G.limit = limit; G.configure = 1; if (!limit) G.purge = 1;
  pthread_cond_broadcast(&cv); pthread_mutex_unlock(&mu);
}
void vcache_clear(int notify) {
  vcache_close();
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
  /* Include the full URL when there is no independent file hint. A changed
     link with a filename is still just a candidate until checked above. */
  const char *scope[] = {account, profile, addon, st->addon, id, vid, st->filename, st->hdrs,
                         st->filename[0] ? "" : st->url};
  return fields(scope, sizeof scope / sizeof scope[0]);
}
int vcache_current(const VcacheUrls *urls, const Stream *st, const char *id, const char *vid) {
  VcsHash key = source_scope(st, id, vid, NULL);
  return equal(&key, &urls->scope);
}
int vcache_open(const Stream *st, const char *id, const char *vid, double resume, VcacheUrls *out) {
  vcache_close();
  memset(out, 0, sizeof *out);
  if (!G.started || !G.limit || !st || st->p2p || st->rhdrs[0] || !vc_eligible(st->url, st->hdrs)) return 0;
  pthread_mutex_lock(&mu);
  int busy = G.live >= 3; /* previous sources still cancelling I/O */
  pthread_mutex_unlock(&mu);
  if (busy) return 0;
  Session *s = calloc(1, sizeof *s);
  if (!s) return 0;
  s->serial = ++G.serial; if (!s->serial) s->serial = ++G.serial;
  s->resume = resume; s->want = s->mark = s->ms = -1; s->begin = mono();
  strcpy(s->url, st->url); strcpy(s->headers, st->hdrs);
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
void vcache_position(double seconds, long long keyframe) {
  if (!(seconds >= 0 && seconds < 1e8)) return;
  pthread_mutex_lock(&mu);
  Session *s = G.active;
  if (s && alive(s) && s->info.ready) {
    long long ms = (long long)(seconds * 1000);
    s->lastAdvance = s->ms >= 0 && ms > s->ms && ms - s->ms < 5000 ? mono() : 0;
    s->ms = ms;
    if (keyframe >= 0 && keyframe < s->size) s->mark = keyframe;
    pthread_cond_broadcast(&cv);
  }
  pthread_mutex_unlock(&mu);
}
int vcache_stats(VcacheStats *out) {
  pthread_mutex_lock(&mu);
  int active = G.active != NULL;
  if (active) *out = G.active->info; else memset(out, 0, sizeof *out);
  pthread_mutex_unlock(&mu);
  return active;
}
