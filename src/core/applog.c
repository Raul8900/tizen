/* stderr becomes a pipe; a thread reads it, passes every byte on to where stderr went before (so the terminal
   and /tmp/<appid>.log read as they always did) and keeps each line scrubbed and time-stamped in applog.log in
   the data folder (400 KB, then the newer half is kept) and in memory (the last 300). A crash puts stderr back
   before the crash report is written, so the report reaches the terminal / device log even though this
   thread never sees it. */
#include "core/applog.h"
#include "core/store.h"
#include "core/crashrep.h"
#include "core/logseal.h"
#include "core/net.h"
#include "core/update.h"
#include "core/stremio.h"
#include "core/scrobble.h"
#include "platform/plat.h"
#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <dlfcn.h>
#include <setjmp.h>
#include <stdint.h>
#if (defined(__arm__) || defined(__aarch64__)) && defined(__linux__)
#include <ucontext.h>
#if defined(__aarch64__) /* 64-bit Android TV boxes: the same registers under their arm64 names */
#define CR_PC(u) (u)->uc_mcontext.pc
#define CR_LR(u) (u)->uc_mcontext.regs[30]
#define CR_SP(u) (u)->uc_mcontext.sp
#else
#define CR_PC(u) (u)->uc_mcontext.arm_pc
#define CR_LR(u) (u)->uc_mcontext.arm_lr
#define CR_SP(u) (u)->uc_mcontext.arm_sp
#endif
#endif
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/resource.h>
#ifndef SB_APP_ID
#define SB_APP_ID "tv.stremioorigin.app"
#endif

#define APPLOG_MAX (400 * 1024)
#define RING 300
static int teeFd = -1, fileFd = -1, pipeR = -1, pipeW = -1; /* (pipeW: the pipe's own end, kept for applog_line) */
static volatile int exiting, drained;
/* this build's id: tools/elfstrip.py writes a hash of the linked binary over the dots, so a crash report names the
   exact build its addresses belong to (getlogs.js names them only from that build's symbols) */
__attribute__((used)) static const char buildId[] = "SBBUILDID:................................";
/* the build's id: stamped into the binary after linking where the build does that (the TVs: tools/build.sh); a build
   that does not (the phones: still dots) gives the source's own revision it was made from, SB_GITREV, which names its
   kept debug copy (dist/dbg/<revision>): a crash's addresses can be named either way. Signal-safe (a pointer, no copy) */
const char *applog_build_id(void) {
#ifdef SB_GITREV
  static char rev[16]; if (buildId[10] == '.') { if (!rev[0]) { int n = 0; for (const char *c = SB_GITREV; *c && n < 12 && ((*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'f')); c++) rev[n++] = *c; rev[n] = 0; } if (rev[0]) return rev; } /* (its hex alone: "+..." of a build from changes not committed is no id the relay takes) */
#endif
  return buildId + 10; }
static char filePath[1100], crashVer[32] = "?"; /* (the version read before any crash: nothing is read in the handler) */
static long fileSize;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static char *ring[RING]; static int ringHead, ringN;
static unsigned long lineCount; /* lines kept so far, the share's own left out: a share is reused only while it stays the same (under mu) */
static long long logWritten; /* cumulative bytes written to applog.log on the reader thread (under mu) */
long long applog_bytes_written(void) { pthread_mutex_lock(&mu); long long n = logWritten; pthread_mutex_unlock(&mu); return n; }

static void write_all(int fd, const char *p, size_t n) { while (n && fd >= 0) { ssize_t w = write(fd, p, n); if (w < 0) { if (errno == EINTR) continue; return; } p += w; n -= (size_t)w; } }
/* 2026-10-25T10:33:00.123Z, as new Date().toISOString() */
static void iso_now(char out[32]) {
  struct timeval tv; gettimeofday(&tv, NULL); time_t t = tv.tv_sec; struct tm tm; gmtime_r(&t, &tm);
  snprintf(out, 32, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, (int)(tv.tv_usec / 1000));
}
static void rotate(void) {
  FILE *f = fopen(filePath, "rb"); if (!f) return;
  fseek(f, 0, SEEK_END); long n = ftell(f); long from = n - APPLOG_MAX / 2; if (from < 0) from = 0;
  char *b = malloc((size_t)(n - from) + 1); fseek(f, from, SEEK_SET); size_t g = fread(b, 1, (size_t)(n - from), f); fclose(f);
  size_t k = 0; if (from > 0) { while (k < g && b[k] != '\n') k++; if (k < g) k++; } /* from the next whole line */
  char tmp[1200]; snprintf(tmp, sizeof tmp, "%s.tmp", filePath);
  FILE *o = fopen(tmp, "wb"); if (o) { size_t w = fwrite(b + k, 1, g - k, o); fclose(o); rename(tmp, filePath); if (w > 0) { pthread_mutex_lock(&mu); logWritten += (long long)w; pthread_mutex_unlock(&mu); } }
  free(b);
  close(fileFd); fileFd = open(filePath, O_WRONLY | O_CREAT | O_APPEND, 0644); fileSize = (long)(g - k);
}
static unsigned shareSeen, shareWant; /* the "[logs] sharing" marks the writer thread has taken in, and the one a share waits for */
/* what the kept log (the one shared) leaves out, the terminal and the TV's own log keeping every line: the frame
   report's block once a minute (it came every 300 frames), the pictures' line every 3 minutes, the memory line every 3
   minutes or when the screen it names changes (a crash report reads the screen from it), and the sound server's warning
   about its folder once a run (it came at every sound) */
static int keep_line(const char *line) {
  static double frameAt = -1e9, imgAt = -1e9, memAt = -1e9; static int frameKeep = 1, xdgSaid; static char memScr[40];
  struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); double now = ts.tv_sec + ts.tv_nsec / 1e9;
  if (!strncmp(line, "[frame] ", 8)) { if (!strncmp(line, "[frame] pictures", 16)) { frameKeep = now - frameAt >= 60; if (frameKeep) frameAt = now; } return frameKeep; }
  if (!strncmp(line, "[img] ", 6)) { if (now - imgAt < 180) return 0; imgAt = now; return 1; }
  if (!strncmp(line, "[mem] ", 6)) { const char *d = NULL; for (const char *q = line; (q = strstr(q, "\xc2\xb7 ")); q++) d = q; char scr[40]; snprintf(scr, sizeof scr, "%s", d ? d + 3 : "");
    if (now - memAt < 180 && !strcmp(scr, memScr)) return 0; memAt = now; snprintf(memScr, sizeof memScr, "%s", scr); return 1; }
  if (strstr(line, "XDG_RUNTIME_DIR")) { if (xdgSaid) return 0; xdgSaid = 1; return 1; }
  return 1; }
static void take_line(const char *line) {
  if (!*line || !keep_line(line)) return;
  char *s = logscrub_line(line), ts[32]; if (!s) return; iso_now(ts); /* (no memory: the line not kept) */
  size_t n = strlen(ts) + 1 + strlen(s) + 1; char *e = malloc(n + 1); if (!e) { free(s); return; } snprintf(e, n + 1, "%s %s\n", ts, s); free(s);
  write_all(fileFd, e, n); fileSize += (long)n;
  if (fileSize > APPLOG_MAX) rotate();
  e[n - 1] = 0;
  pthread_mutex_lock(&mu);
  if (fileFd >= 0) logWritten += (long long)n;
  if (strncmp(line, "[logs]", 6)) lineCount++; else if (!strncmp(line, "[logs] sharing", 14)) shareSeen++; /* (the share's own mark: every line before it is in) */
  if (ringN == RING) { free(ring[ringHead]); ring[ringHead] = e; ringHead = (ringHead + 1) % RING; }
  else ring[(ringHead + ringN++) % RING] = e;
  pthread_mutex_unlock(&mu);
}
static void *reader(void *arg) {
  (void)arg; static char buf[8192], line[4096]; size_t ln = 0;
  for (;;) {
    struct pollfd p = { pipeR, POLLIN, 0 }; int r = poll(&p, 1, exiting ? 0 : 250);
    if (r <= 0) { if (exiting) break; continue; }
    ssize_t n = read(pipeR, buf, sizeof buf);
    if (n == 0) break; if (n < 0) { if (errno == EAGAIN || errno == EINTR) continue; break; }
    write_all(teeFd, buf, (size_t)n);
    for (ssize_t i = 0; i < n; i++) {
      if (buf[i] == '\n' || ln == sizeof line - 1) { line[ln] = 0; take_line(line); ln = 0; if (buf[i] == '\n') continue; }
      line[ln++] = buf[i];
    }
  }
  drained = 1; return NULL;
}
/* the normal end: what is still in the pipe reaches the terminal before the process goes */
static void at_exit(void) {
  if (teeFd < 0) return; fflush(stderr); dup2(teeFd, 2); exiting = 1;
  for (int i = 0; i < 100 && !drained; i++) usleep(5000);
}
/* ---- crashes: stderr straight to its old place, the pipe's rest after it, then the app's own handler ---- */
static const int SIGS[] = { SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGFPE, SIGALRM };
static struct sigaction oldAct[sizeof SIGS / sizeof SIGS[0]];
static void drain_now(void) {
  char b[4096]; ssize_t n;
  dup2(teeFd, 2);
  while ((n = read(pipeR, b, sizeof b)) > 0) write_all(teeFd, b, (size_t)n);
}
/* a real unwind for the crash record, where the system has one (Android's libunwind, a webOS libgcc): looked up once at
   start, never in the handler; the frames' addresses kept in static memory */
typedef int (*UwTraceFn)(void *ctx, void *arg); static int (*unwindFn)(UwTraceFn, void *); static uintptr_t (*ipFn)(void *);
__attribute__((unused)) static unsigned long uw[32]; __attribute__((unused)) static volatile int nUw, inUnwind;
__attribute__((unused)) static int uw_step(void *ctx, void *arg) { (void)arg; if (nUw >= 32) return 5; /* _URC_END_OF_STACK */ unsigned long ip = (unsigned long)ipFn(ctx); if (ip) uw[nUw++] = ip; return 0; }
static void uw_find(void) { void *h = dlopen(NULL, RTLD_NOW); if (!h) return; *(void **)&unwindFn = dlsym(h, "_Unwind_Backtrace"); *(void **)&ipFn = dlsym(h, "_Unwind_GetIP"); if (!unwindFn || !ipFn) { unwindFn = NULL; ipFn = NULL; } }
/* the record is built in static memory and written with one write(): the log's own thread writes its lines into the
   same file, and a record cut by one of them loses its end (its signature then "unknown") */
static char rb[32768]; static size_t rbn;
static void ra(const char *p, size_t n) { if (rbn + n > sizeof rb) n = sizeof rb - rbn; memcpy(rb + rbn, p, n); rbn += n; }
static void ras(const char *p) { ra(p, strlen(p)); }
static void rflush(void) { if (rbn) write_all(fileFd, rb, rbn); rbn = 0; }
/* /proc/self/maps read a piece at a time, line by line (it is hundreds of KB on Android: never whole in memory) */
typedef struct { unsigned long lo, hi; unsigned char used; } XRange;
#define XR_MAX 4096
static XRange xr[XR_MAX]; static int nx; static unsigned long spLo, spHi, spAt;
static unsigned long hexv(const char **c) { unsigned long v = 0; while (**c && **c != '-' && **c != ' ') { char h = **c; v = v * 16 + (unsigned long)(h <= '9' ? h - '0' : (h | 32) - 'a' + 10); (*c)++; } return v; }
static int own_lib(const char *q, int len) { return memmem(q, (size_t)len, "stremioorigin", 13) || memmem(q, (size_t)len, "libsbengine", 11) || memmem(q, (size_t)len, "libsbdts", 8) || memmem(q, (size_t)len, "libmain", 7); }
static int xIdx;
static void maps_pass1(const char *q, int len) { /* the code ranges (the app's own marked), and the readable range the stack pointer is in */
  const char *c = q; unsigned long lo = hexv(&c); if (*c == '-') c++; unsigned long hi = hexv(&c); if (*c == ' ') c++;
  if (spAt >= lo && spAt < hi && *c == 'r') { spLo = lo; spHi = hi; }
  if (memmem(q, (size_t)len, " r-xp ", 6) && nx < XR_MAX) { xr[nx].lo = lo; xr[nx].hi = hi; xr[nx].used = (unsigned char)own_lib(q, len); nx++; } }
static void maps_pass2(const char *q, int len) { /* the map line of every code range one of the addresses fell in */
  if (!memmem(q, (size_t)len, " r-xp ", 6)) return; int i = xIdx++; if (i >= nx || !xr[i].used) return; xr[i].used = 2; /* (2: written) */
  ras("[crash] map "); ra(q, (size_t)len); ra("\n", 1); }
static void maps_new(const char *q, int len) { if (!memmem(q, (size_t)len, " r-xp ", 6)) return; int i = xIdx++; if (i >= nx || xr[i].used != 1) return; xr[i].used = 2; ras("[crash] map "); ra(q, (size_t)len); ra("\n", 1); } /* (after the unwind: the ones it added) */
static void maps_each(const char *path, void (*fn)(const char *, int)) {
  static char ch[4096], ln[1024]; int ll = 0; int fd = open(path, O_RDONLY); if (fd < 0) return; ssize_t r;
  while ((r = read(fd, ch, sizeof ch)) > 0) for (ssize_t i = 0; i < r; i++) { if (ch[i] == '\n') { fn(ln, ll); ll = 0; } else if (ll < (int)sizeof ln - 1) ln[ll++] = ch[i]; }
  if (ll) fn(ln, ll); close(fd); }
static int in_x(unsigned long v) { int a = 0, z = nx - 1; while (a <= z) { int m = (a + z) / 2; if (v < xr[m].lo) z = m - 1; else if (v >= xr[m].hi) a = m + 1; else return m; } return -1; } /* (the maps are in address order) */
static int code_addr(unsigned long v) {
#if defined(__aarch64__)
  return (v & 3) == 0; /* (arm64: every instruction on 4 bytes) */
#else
  return (v & 1) || (v & 3) == 0; /* (32-bit ARM: a Thumb return address is odd, an ARM one 4-aligned: both) */
#endif
}
/* the record of a crash or a freeze: head (its first line, "[crash] signal N" or "[crash] freeze main"), the version,
   the address, pc and lr, the code addresses on the stack (within the stack's own mapping) and the map line of every
   library they fall in; written at once. Then, for a crash where the system has one, a real unwind and the maps it
   added, in a second write: a fault inside the unwind still leaves the first part whole. "[crash] end" closes it */
static void write_record(const char *head, siginfo_t *si, void *uc, int unwind) {
  rbn = 0; ras(head);
#if (defined(__arm__) || defined(__aarch64__)) && defined(__linux__)
  { ucontext_t *u = uc; char b[600]; int n = snprintf(b, sizeof b, "[crash] version %s build %.12s addr %p pc %p lr %p\n", crashVer, applog_build_id(), si ? si->si_addr : NULL, (void *)CR_PC(u), (void *)CR_LR(u)); if (n > 0) ra(b, (size_t)n);
    nx = 0; spLo = spHi = 0; spAt = (unsigned long)CR_SP(u); maps_each("/proc/self/maps", maps_pass1);
    { unsigned long pc = (unsigned long)CR_PC(u), lr = (unsigned long)CR_LR(u); int f; if ((f = in_x(pc)) >= 0) xr[f].used = 1; if ((f = in_x(lr)) >= 0) xr[f].used = 1; }
    int k2 = snprintf(b, sizeof b, "[crash] stack"), got = 0;
    if (spHi) { const unsigned long *sp = (const unsigned long *)spAt; for (int w = 0; w < 256 && got < 24 && k2 < (int)sizeof b - 20 && (unsigned long)(sp + w + 1) <= spHi; w++) { unsigned long v = sp[w]; int f = in_x(v); if (f >= 0 && code_addr(v)) { k2 += snprintf(b + k2, sizeof b - (size_t)k2, " %lx", v); if (!xr[f].used) xr[f].used = 1; got++; } } }
    else k2 += snprintf(b + k2, sizeof b - (size_t)k2, " (its pointer is outside a readable mapping)");
    b[k2++] = '\n'; ra(b, (size_t)k2);
#if defined(SB_TPK)
    { extern char __executable_start[], etext[]; int k = snprintf(b, sizeof b, "[crash] map %08lx-%08lx r-xp 00000000 00:00 0 libstremioorigin.so\n", (unsigned long)__executable_start, (unsigned long)etext); if (k > 0) ra(b, (size_t)k); } /* (Samsung 4a173867: our library, laid out by our own loader, has no name in the maps: its own range, named) */
#endif
    xIdx = 0; maps_each("/proc/self/maps", maps_pass2);
    if (!(unwind && unwindFn && ipFn && !inUnwind)) { ras("[crash] end\n"); rflush(); return; }
    rflush(); /* (the stack and maps kept: now the unwind, which can fault in a system library) */
    inUnwind = 1; nUw = 0; alarm(3); unwindFn(uw_step, NULL); alarm(0); inUnwind = 0; /* (an unwind stuck on a lock the crash left held: the alarm ends the app, the first part already written) */
    if (nUw > 1) { int k3 = snprintf(b, sizeof b, "[crash] unwind"); for (int i = 0; i < nUw && k3 < (int)sizeof b - 20; i++) { k3 += snprintf(b + k3, sizeof b - (size_t)k3, " %lx", uw[i]); int f = in_x(uw[i]); if (f >= 0 && !xr[f].used) xr[f].used = 1; }
      b[k3++] = '\n'; ra(b, (size_t)k3); xIdx = 0; maps_each("/proc/self/maps", maps_new); }
    ras("[crash] end\n"); rflush(); return; }
#else
  (void)si; (void)uc; (void)unwind; (void)maps_each; (void)in_x; (void)code_addr; (void)maps_pass1; (void)maps_pass2; (void)maps_new;
  ras("[crash] end\n"); rflush();
#endif
}
/* ---- a freeze: the main loop beats each frame (applog_heartbeat) while in front; a watchdog thread finds 15 one-second
   looks in a row with no beat and signals the main thread, whose handler writes where it is stuck, the same record as
   a crash ("[crash] freeze main" first, never an unwind): the next start reports it as a hang. If it comes back, a line
   says after how long, and the app goes on. A look that came more than 3 s after the one before (the app frozen by
   the system, suspended, stopped) starts the count again ---- */
__attribute__((weak)) int app_breadcrumbs(char *out, size_t cap) { (void)cap; out[0] = 0; return 0; } /* (core/app.c: the last inputs; none in the tests) */
static volatile Uint32 hbAt; static volatile int hbFront, hbHung, hangDone, inHang; static Uint32 hungAt; static pthread_t mainTid; static sigjmp_buf hangJmp;
void applog_heartbeat(int front) { hbAt = SDL_GetTicks(); hbFront = front; if (hbHung && front) { hbHung = 0; fprintf(stderr, "[hang] the main thread came back after %u s\n", (unsigned)((SDL_GetTicks() - hungAt) / 1000)); } }
static void on_hang(int sig, siginfo_t *si, void *uc) { (void)sig; if (fileFd < 0) { hangDone = 1; return; }
  if (!sigsetjmp(hangJmp, 1)) { inHang = 1; write_record("[crash] freeze main\n", si, uc, 0); }
  else { static const char m[] = "[crash] freeze main\n[crash] note: its place could not be read\n[crash] end\n"; write_all(fileFd, m, sizeof m - 1); } /* (a fault while reading it: the app goes on) */
  inHang = 0; hangDone = 1; }
static void *watchdog(void *arg) { (void)arg; Uint32 seen = 0, lastLook = 0; int still = 0;
  for (;;) { sleep(1); Uint32 now = SDL_GetTicks(), at = hbAt; int gap = lastLook && now - lastLook > 3000; lastLook = now;
    if (!at || !hbFront || hbHung || gap || at != seen) { seen = at; still = 0; continue; }
    if (++still < 15) continue;
    still = 0; hbHung = 1; hungAt = at; hangDone = 0; fprintf(stderr, "[hang] no frame for %u s while in front: where the main thread is, written\n", (unsigned)((now - at) / 1000));
    pthread_kill(mainTid, SIGUSR2);
    for (int i = 0; i < 30 && !hangDone; i++) usleep(100000); /* (its record written first: the inputs after it, never inside it) */
    { static char cr[3200]; if (app_breadcrumbs(cr, sizeof cr) > 0) fputs(cr, stderr); } } /* (the inputs before it: the main thread is stuck, the ring holds still) */
  return NULL; }
/* the system asked the app to end (the TV going off, the launcher closing it): an orderly end, said in the kept log
   as an exit, so the next start never takes it for a kill */
static void on_term(int sig) { if (fileFd >= 0) { char m[64] = "[exit] ended by the system (signal "; size_t k = strlen(m); if (sig >= 10) m[k++] = (char)('0' + sig / 10); m[k++] = (char)('0' + sig % 10); m[k++] = ')'; m[k++] = '\n'; write_all(fileFd, m, k); }
  signal(sig, SIG_DFL); raise(sig); }
#if defined(SB_TPK) && defined(__arm__) && defined(__linux__)
/* a fault outside our code handed to the .NET runtime: first a line saying where (pc, lr and the maps lines holding
   them), three a session at most (the runtime's own null references come this way too). Only open, read and write */
static unsigned long ffPc, ffLr; static int ffSaid;
static void hex8(char *o, unsigned long v) { static const char H[] = "0123456789abcdef"; for (int i = 7; i >= 0; i--) { o[i] = H[v & 15]; v >>= 4; } }
static unsigned long ff_hex(const char *l, int n, int *i) { unsigned long v = 0; while (*i < n) { char c = l[*i]; int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; if (d < 0) break; v = v * 16 + (unsigned long)d; (*i)++; } return v; }
static void ff_map(const char *l, int n) { int i = 0; unsigned long lo = ff_hex(l, n, &i); if (i >= n || l[i] != '-') return; i++; unsigned long hi = ff_hex(l, n, &i);
  if ((ffPc >= lo && ffPc < hi) || (ffLr >= lo && ffLr < hi)) { static const char h[] = "[crash] outside: "; write_all(fileFd, h, sizeof h - 1); write_all(fileFd, l, (size_t)n); write_all(fileFd, "\n", 1); } }
static void ff_say(int sig, unsigned long pc, unsigned long lr) {
  if (fileFd < 0 || ffSaid >= 3) return; ffSaid++; ffPc = pc; ffLr = lr;
  char m[128] = "[crash] a fault outside the app's code (signal "; size_t k = strlen(m); m[k++] = (char)('0' + sig / 10 % 10); m[k++] = (char)('0' + sig % 10);
  memcpy(m + k, ", pc ", 5); k += 5; hex8(m + k, pc); k += 8; memcpy(m + k, " lr ", 4); k += 4; hex8(m + k, lr); k += 8;
  static const char t[] = "), handed to the runtime\n"; memcpy(m + k, t, sizeof t - 1); k += sizeof t - 1; write_all(fileFd, m, k);
  maps_each("/proc/self/maps", ff_map); }
#endif
static void on_signal(int sig, siginfo_t *si, void *uc) {
#if defined(SB_TPK) && defined(__arm__) && defined(__linux__)
  { /* Samsung: inside the .NET runtime, a fault outside our library is first the runtime's (a null reference in its
       own code comes as SIGSEGV and is caught there): handed to it untouched; if it is not its own, it ends the app
       itself (abort: SIGABRT comes back here and is written) */
    extern char __executable_start[], etext[]; unsigned long pc = (unsigned long)CR_PC((ucontext_t *)uc);
    int ours = pc >= (unsigned long)__executable_start && pc < (unsigned long)etext;
    if (!ours && sig != SIGABRT && sig != SIGALRM) ff_say(sig, pc, (unsigned long)CR_LR((ucontext_t *)uc));
    if (!ours && sig != SIGABRT) for (size_t i = 0; i < sizeof SIGS / sizeof SIGS[0]; i++) if (SIGS[i] == sig) {
      struct sigaction *o = &oldAct[i];
      if ((o->sa_flags & SA_SIGINFO) && o->sa_sigaction) { o->sa_sigaction(sig, si, uc); return; }
      if (!(o->sa_flags & SA_SIGINFO) && o->sa_handler != SIG_DFL && o->sa_handler != SIG_IGN) { o->sa_handler(sig); return; }
    } }
#endif
  if (inHang && pthread_equal(pthread_self(), mainTid)) siglongjmp(hangJmp, 1); /* (a fault while a freeze's record was read: back to it, the app goes on) */
  { static volatile int inSig; static pthread_t owner; /* a fault while writing the record: the default end, never a loop; another thread's crash at the same moment waits for this record */
    if (__sync_lock_test_and_set(&inSig, 1)) { if (!pthread_equal(owner, pthread_self())) { struct timespec ts = { 0, 10000000 }; for (int i = 0; i < 300; i++) nanosleep(&ts, NULL); } signal(sig, SIG_DFL); raise(sig); return; }
    owner = pthread_self(); }
  drain_now();
  if (fileFd >= 0) { /* a mark in the kept log: the next share shows that the app died here */
    char m[64] = "[crash] signal "; size_t k = strlen(m); char d[8]; int nd = 0, v = sig; do { d[nd++] = (char)('0' + v % 10); v /= 10; } while (v && nd < 8);
    while (nd) m[k++] = d[--nd]; m[k++] = '\n'; m[k] = 0;
    write_record(m, si, uc, 1);
  }
  for (size_t i = 0; i < sizeof SIGS / sizeof SIGS[0]; i++) if (SIGS[i] == sig) {
    struct sigaction *o = &oldAct[i];
    if (o->sa_flags & SA_SIGINFO) { if (o->sa_sigaction) o->sa_sigaction(sig, si, uc); }
    else if (o->sa_handler != SIG_DFL && o->sa_handler != SIG_IGN) o->sa_handler(sig);
    signal(sig, SIG_DFL); raise(sig); /* the app's handler came back (or there was none): the default end */
  }
}
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SB_ASAN_ON 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(SB_ASAN_ON)
void __sanitizer_set_death_callback(void (*cb)(void));
static void on_asan_death(void) { drain_now(); } /* its report went into the pipe: hand it on before the exit */
#endif

/* a line straight into the log, past whatever stderr is now: another library can hold stderr for a moment (libVLC on
   Android, as it opens a film), and a line written then went to that library alone. One write of the whole line (under
   the pipe's atomic size): it never mixes with another (phone-android 2baa3857) */
void applog_line(const char *s) {
  if (!s || !*s) return; char b[4000]; size_t n = strlen(s); if (n > sizeof b - 2) n = sizeof b - 2; memcpy(b, s, n); b[n++] = '\n';
  if (pipeW >= 0 && !exiting) { ssize_t w = write(pipeW, b, n); (void)w; } else fprintf(stderr, "%.*s", (int)n, b); }
void applog_start(const char *dataDir) {
  uw_find(); /* (the unwinder looked up now: never in a signal handler) */
  static int wdOn; if (!wdOn) { wdOn = 1; mainTid = pthread_self(); struct sigaction ha; memset(&ha, 0, sizeof ha); ha.sa_sigaction = on_hang; ha.sa_flags = SA_SIGINFO | SA_RESTART; sigemptyset(&ha.sa_mask); sigaction(SIGUSR2, &ha, NULL);
    pthread_t wt; if (!pthread_create(&wt, NULL, watchdog, NULL)) pthread_detach(wt); /* (the freeze watchdog, one: quiet until the main loop beats) */
    static char alt[65536]; stack_t ss; memset(&ss, 0, sizeof ss); ss.ss_sp = alt; ss.ss_size = sizeof alt; sigaltstack(&ss, NULL); } /* (the main thread's crash handler on a stack of its own: a stack overflow still leaves its record; Android's threads have theirs) */
  if (teeFd >= 0) return;
  snprintf(crashVer, sizeof crashVer, "%s", update_current());
  snprintf(filePath, sizeof filePath, "%s/applog.log", dataDir);
  fileFd = open(filePath, O_WRONLY | O_CREAT | O_APPEND, 0644);
  if (fileFd < 0 && (errno == EACCES || errno == EPERM)) { unlink(filePath); fileFd = open(filePath, O_WRONLY | O_CREAT | O_APPEND, 0644); } /* left by another user (a development run as root): a new one, or nothing would be kept, a crash's mark included */
  if (fileFd >= 0) { struct stat st; if (!fstat(fileFd, &st)) fileSize = (long)st.st_size; if (fileSize > APPLOG_MAX) rotate(); }
  if (fileFd >= 0 && fileSize > 0) { int rf = open(filePath, O_RDONLY); char last = '\n'; if (rf >= 0) { if (lseek(rf, -1, SEEK_END) >= 0 && read(rf, &last, 1) != 1) last = '\n'; close(rf); }
    if (last != '\n') { write_all(fileFd, "\n", 1); fileSize++; } } /* the last session ended inside a line (ended by the system): its start is not glued onto it */
  int unclean = 0; /* did the last session end with its own exit line? (the TV ends an app for memory without a word to it) */
  { int fd = open(filePath, O_RDONLY); if (fd >= 0) { static char t[16385]; off_t n = lseek(fd, 0, SEEK_END), from = n > 16384 ? n - 16384 : 0; lseek(fd, from, SEEK_SET); ssize_t g = read(fd, t, 16384); close(fd);
      if (g > 0) { t[g] = 0; for (ssize_t i = 0; i < g; i++) if (!t[i]) t[i] = '\n'; /* (zeros a power cut left: line ends, the rest still read) */ char *st = NULL; for (char *q = t; (q = strstr(q, "[start] ")); q++) st = q; if (st && !strstr(st, "[exit]") && !strstr(st, "[crash]")) unclean = 1; } } }
  int p[2]; fflush(stderr);
  if (pipe(p)) return;
  teeFd = dup(2); if (teeFd < 0) { close(p[0]); close(p[1]); return; }
  fcntl(teeFd, F_SETFD, FD_CLOEXEC); fcntl(p[0], F_SETFD, FD_CLOEXEC); if (fileFd >= 0) fcntl(fileFd, F_SETFD, FD_CLOEXEC);
  fcntl(p[0], F_SETFL, fcntl(p[0], F_GETFL) | O_NONBLOCK);
#ifdef F_SETPIPE_SZ
  fcntl(p[1], F_SETPIPE_SZ, 1 << 20); /* room for bursts while the thread writes the file: the main thread must never wait on a log line */
#endif
  pipeR = p[0]; dup2(p[1], 2); pipeW = p[1]; fcntl(pipeW, F_SETFD, FD_CLOEXEC);
  setvbuf(stderr, NULL, _IOLBF, 0);
  pthread_t t; if (pthread_create(&t, NULL, reader, NULL)) { dup2(teeFd, 2); return; } pthread_detach(t);
  { static const int TS[] = { SIGTERM, SIGHUP }; for (size_t i = 0; i < 2; i++) { struct sigaction o; sigaction(TS[i], NULL, &o); if (!(o.sa_flags & SA_SIGINFO) && o.sa_handler == SIG_DFL) signal(TS[i], on_term); } } /* (only where nobody else listens for them) */
  for (size_t i = 0; i < sizeof SIGS / sizeof SIGS[0]; i++) {
    struct sigaction o; sigaction(SIGS[i], NULL, &o); oldAct[i] = o;
    if (SIGS[i] == SIGALRM && !(o.sa_flags & SA_SIGINFO) && (o.sa_handler == SIG_DFL || o.sa_handler == SIG_IGN)) continue; /* nobody listens for it */
    struct sigaction a; memset(&a, 0, sizeof a); a.sa_sigaction = on_signal; a.sa_flags = SA_SIGINFO | SA_ONSTACK; sigemptyset(&a.sa_mask); sigaction(SIGS[i], &a, NULL);
  }
#if defined(__SANITIZE_ADDRESS__) || defined(SB_ASAN_ON)
  __sanitizer_set_death_callback(on_asan_death);
#endif
  atexit(at_exit);
  { extern void crashrep_snapshot(const char *, const char *); crashrep_snapshot(dataDir, filePath); } /* (a crash in the last session copied aside before this one writes) */
  if (unclean) fprintf(stderr, "[start] the last session ended without its exit line: the TV ended it (memory) or it stopped answering (its last [mem] lines above say how big it was)\n");
}

/* ---- the bundle ---- */
__attribute__((weak)) const char *plat_log_header(void) { return ""; } /* (a platform with more to say about itself gives it) */
typedef struct { char *p; size_t n, cap; } Buf;
static void b_add(Buf *b, const char *s) { if (!s) return; size_t l = strlen(s); if (b->n + l + 1 > b->cap) { size_t nc = (b->n + l + 1) * 2 + 256; char *np = realloc(b->p, nc); if (!np) return; b->p = np; b->cap = nc; } memcpy(b->p + b->n, s, l + 1); b->n += l; }
static char *read_file(const char *p, size_t max) { FILE *f = fopen(p, "rb"); if (!f) return NULL; char *b = malloc(max + 1); size_t n = fread(b, 1, max, f); b[n] = 0; fclose(f); for (size_t i = 0; i < n; i++) if (!b[i]) b[i] = '\n'; return b; } /* (zeros left by a power cut: line ends, the rest still read) */
static void json_str(const char *j, const char *key, char *out, size_t cap) { /* a flat "key": "value" from a small system file */
  out[0] = 0; char k[64]; snprintf(k, sizeof k, "\"%s\"", key); const char *p = j ? strstr(j, k) : NULL; if (!p) return;
  p = strchr(p + strlen(k), ':'); if (!p) return; p = strchr(p, '"'); if (!p) return; p++;
  size_t i = 0; while (*p && *p != '"' && i + 1 < cap) out[i++] = *p++; out[i] = 0;
}
static long proc_kb(const char *file, const char *key) {
  char *t = read_file(file, 16384); if (!t) return -1; char *p = strstr(t, key); long v = p ? atol(p + strlen(key)) : -1; free(t); return v;
}
static char *shSnap; /* the addons and the settings as a share starts: made on the main thread (they belong to it), added by the job */
/* the installed addons (name, id, what they serve, on or off here, the kind of host: never their address) and the
   settings that are not the defaults, for the developer reading a share */
static char shReason[12]; /* (defined below, with the share) */
__attribute__((weak)) int live_share_text(char *out, size_t cap) { (void)cap; out[0] = 0; return 0; } /* (core/live.c; none in the tests) */
__attribute__((weak)) int cast_phones(void) { return 0; }
static char *share_snapshot(void) {
  Buf b = { 0 }; char l[600]; cJSON *all = sb_addons(); const cJSON *ad; int n = 0;
  { static char cx[4096]; if (crashrep_ctx_dump(cx, sizeof cx) > 0) { b_add(&b, "\n== device and playback (latest of each) ==\n"); b_add(&b, cx); } } /* the TV, its sound, storage, conversions, the last film: mapped across TVs */
  b_add(&b, "\n== addons ==\n");
  cJSON_ArrayForEach(ad, all) { const cJSON *man = cJSON_GetObjectItemCaseSensitive(ad, "manifest"), *x; char res[160] = "", ty[120] = ""; size_t rl = 0, tl = 0;
    cJSON_ArrayForEach(x, cJSON_GetObjectItemCaseSensitive(man, "resources")) { const char *nm = cJSON_IsString(x) ? x->valuestring : cJSON_IsString(cJSON_GetObjectItemCaseSensitive(x, "name")) ? cJSON_GetObjectItemCaseSensitive(x, "name")->valuestring : NULL; if (nm && rl + strlen(nm) + 2 < sizeof res) rl += (size_t)snprintf(res + rl, sizeof res - rl, "%s%s", rl ? "," : "", nm); }
    cJSON_ArrayForEach(x, cJSON_GetObjectItemCaseSensitive(man, "types")) if (cJSON_IsString(x) && tl + strlen(x->valuestring) + 2 < sizeof ty) tl += (size_t)snprintf(ty + tl, sizeof ty - tl, "%s%s", tl ? "," : "", x->valuestring);
    const cJSON *nm = cJSON_GetObjectItemCaseSensitive(man, "name"), *id = cJSON_GetObjectItemCaseSensitive(man, "id"), *tu = cJSON_GetObjectItemCaseSensitive(ad, "transportUrl");
    snprintf(l, sizeof l, "%s (%s) · %s · %s · %s · %s\n", cJSON_IsString(nm) ? nm->valuestring : "?", cJSON_IsString(id) ? id->valuestring : "?", res[0] ? res : "-", ty[0] ? ty : "-", sb_addon_on(ad) ? "on" : "off", sb_host_class(cJSON_IsString(tu) ? tu->valuestring : ""));
    b_add(&b, l); n++; }
  if (!n) b_add(&b, "(none)\n");
  static const char *const K[][2] = { { "subsLang", "eng" }, { "subsMode", "all" }, { "subtitleSize", "2" }, { "subsPosPct", "8" }, { "subsAssStyle", "styled" }, { "defaultAudioTrack", "orig" }, { "dtsMode", "auto" },
    { "aspectMode", "fit" }, { "autoBest", "false" }, { "bingeWatch", "true" }, { "nextCard", "large" }, { "skipIntro", "auto" }, { "seekStep", "10" }, { "seekPreviews", "true" }, { "showChapters", "true" },
    { "p2pTcpOnly", "auto" }, { "playFromHome", "false" }, { "homeStyle", "0" }, { "trailerPlace", "bg" }, { "uiLang", "auto" }, { "crashReports", "" } };
  b_add(&b, "\n== settings not at their defaults ==\n"); int d = 0;
  for (size_t i = 0; i < sizeof K / sizeof K[0]; i++) { const char *v = store_get(K[i][0], K[i][1]); if (strcmp(v, K[i][1])) { snprintf(l, sizeof l, "%s = %.60s\n", K[i][0], v); b_add(&b, l); d++; } }
  snprintf(l, sizeof l, "torrent server: %s\n", store_get("torrentServer", "")[0] ? "set" : "none"); b_add(&b, l); /* (set or not: never its address) */
  if (!d) b_add(&b, "(all at their defaults)\n");
  { char rs[16]; pthread_mutex_lock(&mu); snprintf(rs, sizeof rs, "%s", shReason); pthread_mutex_unlock(&mu); /* (Live TV or Phone or cast picked: what live and the phones were doing) */
    if (!strcmp(rs, "live") || !strcmp(rs, "cast")) { static char lt[2400]; if (live_share_text(lt, sizeof lt) > 0) { b_add(&b, "\n== live ==\n"); b_add(&b, lt); } }
    if (!strcmp(rs, "cast")) { snprintf(l, sizeof l, "\n== phones ==\nconnected now: %d\n", cast_phones()); b_add(&b, l); } }
  { static char cr[3200]; if (app_breadcrumbs(cr, sizeof cr) > 0) { b_add(&b, "\n== the last inputs ==\n"); b_add(&b, cr); } } /* (keys and clicks, where; never typed text) */
  return b.p; }
static int shSigned = -1, shTrakt = -1; /* signed in, Trakt connected: read on the main thread as a share starts (yes or no only) */
/* a kept line scrubbed again for a share; a crash record's own lines ("[crash] map", stack, pc and lr: written raw by
   the signal handler) left whole here: their address ranges and ids name where it crashed, and the share's scrub
   (logscrub_share) still cleans their paths */
static char *rescrub(const char *s) { const char *t = s; if (t[0] >= '0' && t[0] <= '9') { const char *z = strstr(t, "Z "); if (z && z - t < 32) t = z + 2; }
  return !strncmp(t, "[crash] ", 8) ? strdup(s) : logscrub_line(s); }
char *applog_bundle(void) {
  Buf b = { 0 }; char ts[32], l[512]; iso_now(ts);
  snprintf(l, sizeof l, "Stremio Origin logs - %s\n", ts); b_add(&b, l);
#if defined(__ANDROID__) && defined(SB_GITREV)
  snprintf(l, sizeof l, "app %s %s (build %s)", SB_APP_ID, update_current(), SB_GITREV); b_add(&b, l); /* (the build its crash addresses belong to: dist/dbg/<build>) */
#else
  snprintf(l, sizeof l, "app %s %s (build %.12s)", SB_APP_ID, update_current(), applog_build_id()); b_add(&b, l);
#endif
  char *os = read_file("/var/run/nyx/os_info.json", 8192), *di = read_file("/var/run/nyx/device_info.json", 8192);
  if (os) { char r[64], c[64], n[64], bid[64]; json_str(os, "webos_release", r, sizeof r); json_str(os, "core_os_release", c, sizeof c); json_str(os, "webos_name", n, sizeof n); json_str(os, "webos_build_id", bid, sizeof bid);
    snprintf(l, sizeof l, "\nwebOS %s (%s) %s", r[0] ? r : c[0] ? c : "?", n, bid); b_add(&b, l); }
  else { snprintf(l, sizeof l, "\n%s", plat_device_name()); b_add(&b, l); }
  if (di) { char m[96], h[96]; json_str(di, "device_name", m, sizeof m); json_str(di, "hardware_id", h, sizeof h); snprintf(l, sizeof l, "\nmodel %s", m[0] ? m : h); b_add(&b, l); }
  free(os); free(di);
  long rss = proc_kb("/proc/self/status", "VmRSS:"), avail = proc_kb("/proc/meminfo", "MemAvailable:");
  if (rss < 0) { struct rusage ru; if (!getrusage(RUSAGE_SELF, &ru)) rss = (long)(ru.ru_maxrss / (ru.ru_maxrss > (1L << 24) ? 1024 : 1)); } /* (no /proc, the Mac and iOS: the peak, in KB; macOS gives bytes) */
  char rs[24] = "?", av[24] = "?"; if (rss >= 0) snprintf(rs, sizeof rs, "%ld", rss / 1024); if (avail >= 0) snprintf(av, sizeof av, "%ld", avail / 1024);
  if (avail >= 0) snprintf(l, sizeof l, "\nnative · app %s MB · TV free %s MB · up %u s", rs, av, (unsigned)(SDL_GetTicks() / 1000)); else snprintf(l, sizeof l, "\nnative · app %s MB · up %u s", rs, (unsigned)(SDL_GetTicks() / 1000)); b_add(&b, l); /* (free memory only where the system tells it: never a "?") */
  { const char *ph = plat_log_header(); if (ph && *ph) { snprintf(l, sizeof l, "\n%s", ph); b_add(&b, l); } } /* the platform's own: the build's processor, the RAM, the storage, how the last session ended */
  if (shSigned >= 0) { snprintf(l, sizeof l, "\naccount: signed in %s · Trakt %s", shSigned ? "yes" : "no", shTrakt == 1 ? "yes" : shTrakt == 2 ? "signed out by Trakt" : "no"); b_add(&b, l); }
  { snprintf(l, sizeof l, "\nnetwork: %s", crashrep_net()); b_add(&b, l); } /* (as the TV last told it; "?" where the platform does not say) */ /* (states only, no names; read on the main thread as the share started) */
  b_add(&b, "\n\n== app ==\n");
  /* the last 400 lines of the kept file (each scrubbed again, as the helper did), else the ones in memory */
  char *f = fileFd >= 0 ? read_file(filePath, APPLOG_MAX + 65536) : NULL, *p = NULL; /* (a file it could not write to: the lines in memory) */
  long lastCrash = -1; if (f) { for (char *q = f; (q = strstr(q, "[crash] signal")); q++) lastCrash = q - f; for (char *q = f; (q = strstr(q, "[crash] java")); q++) if (q - f > lastCrash) lastCrash = q - f; } /* (a native crash, or a Java one written by the platform: Android TV) */ /* (found before the lines below are cut up) */
  if (f && *f) { /* from the end back: 400 lines, the steady reports ([frame], [img], [mem]) only their last ones (they come every few
       seconds and would fill the window: a report's start, its plays and its errors went out of it in ten minutes) */
    size_t n = strlen(f); char *q = f + n; int kept = 0, nf = 0, ni = 0, nm = 0, left = 0;
    while (q > f && kept < 800) { char *e = q; q--; while (q > f && q[-1] != '\n') q--; /* [q, e) one line, its newline included */
      const char *t = strstr(q, "Z ["); int k = 1; if (t && t < e) { t += 2; if (!strncmp(t, "[frame]", 7)) k = nf++ < 12; else if (!strncmp(t, "[img]", 5)) k = ni++ < 6; else if (!strncmp(t, "[mem]", 5)) k = nm++ < 8; }
      if (k) kept++; else { left++; memset(q, 1, (size_t)(e - q - (e[-1] == '\n'))); } }
    p = q;
    /* this run's first lines (version, the TV, its memory, what it plays, the first sync) whenever the window starts after them */
    { char *st = NULL; for (char *x = f; (x = strstr(x, "[start] ")) && x < p; x++) { char *ln = x; while (ln > f && ln[-1] != '\n') ln--; char *ee = strchr(x, '\n'); if (strstr(x, " MB of RAM") && (!ee || strstr(x, " MB of RAM") < ee)) st = ln; }
      if (st) { b_add(&b, "== this run's start ==\n"); char *s2 = st; for (int k = 0; k < 40 && s2 < p && *s2; k++) { char *e2 = strchr(s2, '\n'); size_t ll = e2 ? (size_t)(e2 - s2) : strlen(s2); char *one = malloc(ll + 1); memcpy(one, s2, ll); one[ll] = 0; if (*one && *one != 1) { char *c = rescrub(one); b_add(&b, c); b_add(&b, "\n"); free(c); } free(one); if (!e2) break; s2 = e2 + 1; }
        b_add(&b, "== the latest lines ==\n"); } }
    if (left) { snprintf(l, sizeof l, "(%d older frame, picture and memory reports left out)\n", left); b_add(&b, l); }
    for (char *s = p; *s;) { char *e = strchr(s, '\n'); if (e) *e = 0; if (*s && *s != 1) { char *c = rescrub(s); b_add(&b, c); b_add(&b, "\n"); free(c); } if (!e) break; s = e + 1; } }
  else { pthread_mutex_lock(&mu); for (int i = 0; i < ringN; i++) { b_add(&b, ring[(ringHead + i) % RING]); b_add(&b, "\n"); } pthread_mutex_unlock(&mu); }
  /* the last crash, with the lines before it, when it is further back than the lines above (the app was opened again
     and used before the logs were shared: its report must still be there) */
  if (f && *f && lastCrash >= 0) { char *c = f + lastCrash;
    if (c < p) { char *from = c; int back = 0; while (from > f && back <= 60) { from--; if (*from == '\n') back++; } if (*from == '\n') from++;
      char *to = strstr(c, "[crash] end"); to = to ? strchr(to, '\n') : NULL; if (!to) { to = c; for (int q = 0; q < 40 && to && *to; q++) { to = strchr(to, '\n'); if (to) to++; } }
      b_add(&b, "\n== the last crash ==\n"); for (char *s = from; *s && (!to || s < to);) { char *e = strchr(s, '\n'); if (e) *e = 0; if (*s) { char *cl = rescrub(s); b_add(&b, cl); b_add(&b, "\n"); free(cl); } if (!e) break; s = e + 1; } } }
  free(f);
  { pthread_mutex_lock(&mu); if (shSnap) b_add(&b, shSnap); pthread_mutex_unlock(&mu); } /* (the addons and settings as the share started) */
  /* what the TV itself said about this app: its memory manager's lists (which apps were biggest when it ended one)
     and the launches (an "autoReload" is the TV starting it again after ending it) */
  char *m = read_file("/var/log/messages", 262144);
  if (m) { b_add(&b, "\n== system ==\n"); const char *lns[60]; int k = 0;
    for (char *s = m; *s;) { char *e = strchr(s, '\n'); if (e) *e = 0;
      if (strstr(s, SB_APP_ID) || strstr(s, "stremioorigin") || strstr(s, "memchute") || strstr(s, "Out of memory") || strstr(s, "Killed process")) { lns[k % 60] = s; k++; }
      if (!e) break; s = e + 1; }
    for (int i = k > 60 ? k - 60 : 0; i < k; i++) { char *c = rescrub(lns[i % 60]); b_add(&b, c); b_add(&b, "\n"); free(c); }
    free(m); }
  return b.p;
}

/* ---- Share logs: the bundle without secrets, sealed to the developer's public key below (only the matching
   private key, which never leaves the developer's computer, opens it) and left on telegra.ph (a free public pages
   service, no account) as a page named after a 4-character code and the day. The code finds the page and works for
   a week; shared again with nothing logged since, the same code; anything new, a new code and a new page ---- */
static const char *LS_PUB = "BLIuZNSRmaaEoIiRID5ATg12qGR3pd7hV+F+IgIr4a/7cyTEro30rPMVdNx2R1aXWTCNuCDfC7AV2GKg8tpvG9w=";
const char *applog_pubkey(void) { return LS_PUB; } /* (the crash reports seal to the same key) */
static struct { int running, state; double at; unsigned long lines; char out[64], code[5], *page, lastCode[5]; int lastOk; unsigned long lastLines; } SH; /* lastCode/lastOk: the last share that worked (its code given again when nothing was logged since) */ /* lines: lineCount when its bundle was made */ /* state: 0 working, 1 ok, -1 failed; touched under mu */
static void share_set(int st, const char *out) { pthread_mutex_lock(&mu); SH.state = st; snprintf(SH.out, sizeof SH.out, "%s", out); SH.running = 0; free(SH.page); SH.page = NULL; pthread_mutex_unlock(&mu); }
static const char *api_base(void) { const char *r = getenv("SB_LOGS_RELAY"); return r ? r : "https://api.telegra.ph"; } /* development: a local stand-in */
/* application/x-www-form-urlencoded, as querystring.stringify */
static void form_add(Buf *b, const char *k, const char *v) {
  if (b->n) b_add(b, "&"); b_add(b, k); b_add(b, "=");
  char e[4]; for (const unsigned char *p = (const unsigned char *)v; *p; p++) {
    if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || strchr("-_.!~*'()", *p)) { e[0] = (char)*p; e[1] = 0; }
    else snprintf(e, sizeof e, "%%%02X", *p);
    b_add(b, e); }
}
static cJSON *api_result(int status, const unsigned char *body) { /* j.ok ? j.result : null */
  cJSON *j = status == 200 ? cJSON_Parse((const char *)body) : NULL; cJSON *r = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "ok")) ? cJSON_DetachItemFromObjectCaseSensitive(j, "result") : NULL;
  cJSON_Delete(j); return r;
}
static void api_post(const char *method, const char *form, NetCb cb) {
  char url[256]; snprintf(url, sizeof url, "%s/%s", api_base(), method);
  net_send("POST", url, "Content-Type: application/x-www-form-urlencoded", form, strlen(form), 30000, cb, NULL);
}
static void on_page(int status, const unsigned char *body, size_t len, void *ud) {
  (void)len; (void)ud; cJSON *r = api_result(status, body); const cJSON *p = cJSON_GetObjectItemCaseSensitive(r, "path");
  if (cJSON_IsString(p) && *p->valuestring) { fprintf(stderr, "[logs] shared\n"); pthread_mutex_lock(&mu); memcpy(SH.lastCode, SH.code, 5); SH.lastOk = 1; SH.lastLines = SH.lines; pthread_mutex_unlock(&mu); share_set(1, SH.code); }
  else { const char *why = r || status == 200 ? "relay" : "net"; fprintf(stderr, "[logs] share failed: %s (%d)\n", why, status); share_set(-1, why); } /* (the site answered but refused it: not "no internet") */
  cJSON_Delete(r);
}
static void on_account(int status, const unsigned char *body, size_t len, void *ud) { /* a throwaway author for this one page */
  (void)len; (void)ud; cJSON *r = api_result(status, body); const cJSON *t = cJSON_GetObjectItemCaseSensitive(r, "access_token");
  if (!cJSON_IsString(t) || !*t->valuestring) { cJSON_Delete(r); const char *why = status == 200 ? "relay" : "net"; fprintf(stderr, "[logs] share failed: %s (%d)\n", why, status); share_set(-1, why); return; }
  char title[16], *content; snprintf(title, sizeof title, "sbl %s", SH.code);
  size_t cl = strlen(SH.page) + 64; content = malloc(cl); snprintf(content, cl, "[{\"tag\":\"p\",\"children\":[\"%s\"]}]", SH.page); /* base64 needs no JSON escaping */
  Buf f = { 0 }; form_add(&f, "access_token", t->valuestring); form_add(&f, "title", title); form_add(&f, "content", content); free(content); cJSON_Delete(r);
  api_post("createPage", f.p, on_page); free(f.p);
}
static char shReason[12] = "other", shScreen[20] = "other", shNote[600]; /* note: the viewer's optional line (140 characters) */
void applog_share_note(const char *n) { pthread_mutex_lock(&mu); snprintf(shNote, sizeof shNote, "%s", n ? n : ""); for (char *c = shNote; *c; c++) if (*c == '\n' || *c == '\r') *c = ' '; pthread_mutex_unlock(&mu); }
void applog_share_about(const char *reason, const char *screen) { pthread_mutex_lock(&mu); snprintf(shReason, sizeof shReason, "%s", reason && *reason ? reason : "other"); snprintf(shScreen, sizeof shScreen, "%s", screen && *screen ? screen : "other"); pthread_mutex_unlock(&mu); }
static void hdr_clean(char *s, size_t cap, const char *v) { size_t k = 0; for (const char *p = v; *p && k + 1 < cap; p++) if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || strchr(".+-_ ", *p)) s[k++] = *p; s[k] = 0; }
static void os_label(char *out, size_t cap);
void applog_os_label(char *out, size_t cap) { os_label(out, cap); }
static void os_label(char *out, size_t cap) { /* "webOS 6.3.1" for the relay's list (the full line is in the sealed text) */
  char *os = read_file("/var/run/nyx/os_info.json", 8192); char r[64] = ""; if (os) { json_str(os, "webos_release", r, sizeof r); if (!r[0]) json_str(os, "core_os_release", r, sizeof r); free(os); }
  char t[96]; if (r[0]) snprintf(t, sizeof t, "webOS %s", r); else snprintf(t, sizeof t, "%s", plat_device_name()); hdr_clean(out, cap > 41 ? 41 : cap, t); }
/* the sealed logs straight to the developer's relay (<relay>/l), with the code the viewer sees and what they picked;
   its HTTP status (0: no answer) */
static int relay_post(const char *url, const char *code, const char *page) {
  char ver[32], dev[64], os[48], rs[12], sc[20], h[13][160]; hdr_clean(ver, sizeof ver, update_current()); hdr_clean(dev, sizeof dev, plat_device_name()); os_label(os, sizeof os);
  pthread_mutex_lock(&mu); snprintf(rs, sizeof rs, "%s", shReason); snprintf(sc, sizeof sc, "%s", shScreen); pthread_mutex_unlock(&mu);
  snprintf(h[0], 160, "Content-Type: text/plain"); snprintf(h[1], 160, "X-SB-App: stremio-origin"); snprintf(h[2], 160, "X-SB-Platform: %s", crashrep_platform());
  snprintf(h[3], 160, "X-SB-Version: %s", ver); snprintf(h[4], 160, "X-SB-Build: %.12s", applog_build_id()); snprintf(h[5], 160, "X-SB-Code: %s", code);
  snprintf(h[6], 160, "X-SB-Device: %s", dev); snprintf(h[7], 160, "X-SB-Reason: %s", rs); snprintf(h[8], 160, "X-SB-Screen: %s", sc); snprintf(h[9], 160, "X-SB-OS: %s", os);
  snprintf(h[10], 160, "X-SB-Arch: %s", crashrep_arch()); snprintf(h[11], 160, "X-SB-Form: %s", crashrep_form()); /* (as the crash reports say them) */
  const char *hp[13] = { h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], h[8], h[9], h[10], h[11], NULL };
  return net_post_sync(url, hp, page, strlen(page), 30000); }
static void *share_job(void *arg) {
  (void)arg;
  /* the lines logged before the share are still in the pipe for a moment: the bundle waits (2 s at most) until the
     writer has taken in the share's own mark, so the newest lines, the ones a report is about, are never left out */
  for (int i = 0; i < 200; i++) { pthread_mutex_lock(&mu); int in = shareSeen >= shareWant; pthread_mutex_unlock(&mu); if (in) break; usleep(10000); }
  pthread_mutex_lock(&mu); unsigned long at = lineCount; int same = SH.lastOk && at == SH.lastLines; if (same) memcpy(SH.code, SH.lastCode, 5); pthread_mutex_unlock(&mu);
  if (same) { fprintf(stderr, "[logs] nothing new since the last share: the same code\n"); share_set(1, SH.code); return NULL; } /* (decided now that every line is in, not before: a second report never misses what came after the first) */
  char *b0 = applog_bundle(), *b; { pthread_mutex_lock(&mu); size_t n = strlen(b0) + 96 + strlen(shNote); b = malloc(n); if (b) { if (shNote[0]) snprintf(b, n, "note %s\nreason %s\nscreen %s\n\n%s", shNote, shReason, shScreen, b0); else snprintf(b, n, "reason %s\nscreen %s\n\n%s", shReason, shScreen, b0); } shNote[0] = 0; /* (the note first, then the reason; the note said once) */ pthread_mutex_unlock(&mu); free(b0); if (!b) { share_set(-1, "seal"); return NULL; } } /* (what the viewer picked, first) */
  char *t = b ? logscrub_share(b) : NULL; free(b);
  unsigned char pub[65]; char *page = t && logseal_unb64(LS_PUB, pub, sizeof pub) == 65 ? logseal_seal(SH.code, pub, t, strlen(t)) : NULL; free(t);
  if (!page) { share_set(-1, "seal"); return NULL; }
  const char *lu = crashrep_logs_url();
  if (lu[0]) { int st = relay_post(lu, SH.code, page); /* (SH.code: set before the job, only it writes it) */
    if (st == 200 || st == 201) { fprintf(stderr, "[logs] sent to the developer (%d)\n", st); free(page); pthread_mutex_lock(&mu); memcpy(SH.lastCode, SH.code, 5); SH.lastOk = 1; SH.lastLines = at; pthread_mutex_unlock(&mu); share_set(1, SH.code); return NULL; }
    fprintf(stderr, "[logs] the relay did not take it (%d): the old way\n", st); } /* (full for today, a stopped version, no answer: the code still works, the old way) */
  pthread_mutex_lock(&mu); SH.page = page; SH.lines = at; pthread_mutex_unlock(&mu);
  Buf f = { 0 }; form_add(&f, "short_name", "Origin"); api_post("createAccount", f.p, on_account); free(f.p);
  return NULL;
}
int applog_share_start(void) {
  pthread_mutex_lock(&mu);
  int busy = SH.running;
  pthread_mutex_unlock(&mu);
  if (busy) return 1; /* the running share answers this one too (whether anything was logged since the last one is decided in the job, once every line is in) */
  { shSigned = sb_signed_in() ? 1 : 0; shTrakt = scrobble_state() == TRAKT_LINKED ? 1 : scrobble_state() == TRAKT_RELINK ? 2 : 0; }
  { char *sn = share_snapshot(); pthread_mutex_lock(&mu); free(shSnap); shSnap = sn; pthread_mutex_unlock(&mu); } /* (the addons and settings, on the main thread that owns them) */
  char code[5]; if (!logseal_code(code)) { share_set(-1, "seal"); return 1; }
  pthread_mutex_lock(&mu); SH.running = 1; SH.state = 0; SH.out[0] = 0; memcpy(SH.code, code, 5); SH.at = SDL_GetTicks() / 1000.0; pthread_mutex_unlock(&mu);
  pthread_mutex_lock(&mu); shareWant = shareSeen + 1; pthread_mutex_unlock(&mu);
  fprintf(stderr, "[logs] sharing\n"); fflush(stderr); /* the latest lines reach the kept file first (the job waits for this mark) */
  pthread_t th; if (pthread_create(&th, NULL, share_job, NULL)) { share_set(-1, "seal"); return 1; }
  pthread_detach(th); return 1;
}
int applog_share_state(char *out, size_t cap) {
  pthread_mutex_lock(&mu); int st = SH.state; if (out) snprintf(out, cap, "%s", SH.out); pthread_mutex_unlock(&mu); return st;
}
