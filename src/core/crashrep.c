/* Crash reports: see crashrep.h. Files, in <data>/crash/: pending.txt (the crashed session's last lines and its
   crash record, as the log kept them), pending.meta (when, whether it came at start, tries, its signature, its
   crash line), last (the crash line of the last report taken, so one crash is never taken twice), off-<version>
   (the relay asked this version to stop). The consent: the setting "crashReports" ("true", "false", absent = never
   asked), device-wide. */
#include "sbkeys.h" /* SB_CRASH_URL: the relay's address, from the private keys file (tools/build.sh); empty: off */
#include "core/crashrep.h"
#include "core/app.h"
#include <stdarg.h>
#define CTX_N 12 /* context topics kept (tv, audio, storage, conv, film, playing...) */
#include "cJSON.h"
#include "core/applog.h"
#include "core/i18n.h"
#include "core/logseal.h"
#include "core/net.h"
#include "core/store.h"
#include "core/update.h"
#include "platform/plat.h"
#include <SDL2/SDL.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>

#ifndef SB_CRASH_URL
#define SB_CRASH_URL "" /* the relay's address (tools/crashrelay/README.md); empty: no reports from this build */
#endif
/* the platform as the relay knows it, from the build's target (never "unknown": the relay refuses that) */
#if defined(SB_ANDROIDTV)
#define PLATFORM "androidtv"
#define FORM "tv"
#elif defined(SB_TIZEN)
#define PLATFORM "tizen"
#define FORM "tv"
#elif defined(SB_MAC) /* (before the phones: a phone's Mac preview builds with SB_PHONE and SB_MAC, and is the Mac) */
#define PLATFORM "macos"
#define FORM "desktop"
#elif defined(SB_PHONE) && defined(__APPLE__)
#define PLATFORM "ios"
#define FORM "phone"
#elif defined(SB_PHONE)
#define PLATFORM "android"
#define FORM "phone"
#elif defined(_WIN32)
#define PLATFORM "windows"
#define FORM "desktop"
#else
#define PLATFORM "webos"
#define FORM "tv"
#endif
#if defined(__aarch64__)
#define ARCH "arm64"
#elif defined(__arm__)
#define ARCH "armv7"
#elif defined(__x86_64__)
#define ARCH "x86_64"
#elif defined(__i386__)
#define ARCH "x86"
#else
#define ARCH ""
#endif
#define KEEP_BYTES (48 * 1024) /* the crashed session's end kept: its record and the lines before it */
#define TRIES 3
#define MAX_AGE (7 * 24 * 3600)
#define EARLY_S 30             /* a crash this soon after its session started: sent before the window opens */

extern const char *applog_build_id(void);
extern const char *applog_pubkey(void);
extern char *logscrub_share(const char *text);

static char dir[1100], pendTxt[1200], pendMeta[1200], lastPath[1200];
static int enabled = -1, early, tries, sending, done;
static long long at;
static char sig[80], crashLine[40], kind[8] = "crash"; /* kind: crash, hang, kill or start (the relay groups them apart) */
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static Uint32 startTicks;

/* Share logs' address on the same relay (its /l beside the reports' /r); "" when this build has none. A run that
   points the old way's stand-in somewhere (SB_LOGS_RELAY, the scripted runs: "dead") never reaches the real relay:
   SB_LOGS_L names a stand-in for /l then, else there is none */
static const char crashUrl[] = SB_CRASH_URL; /* (a variable, not the literal: no constant in the test) */
/* each address made once, whole, whichever thread asks first (pthread_once: "done" set before the text was written let
   a second thread read half of it) */
static const char *logsU = ""; static pthread_once_t logsOnce = PTHREAD_ONCE_INIT;
static void logs_url_make(void) { static char u[300]; { const char *dev = getenv("SB_LOGS_L");
    if (dev) snprintf(u, sizeof u, "%s", dev);
    else if (!getenv("SB_LOGS_RELAY")) { if (crashUrl[0]) { snprintf(u, sizeof u, "%s", crashUrl); size_t n = strlen(u); if (n >= 2 && !strcmp(u + n - 2, "/r")) u[n - 1] = 'l'; else u[0] = 0; } } }
  logsU = u; }
const char *crashrep_logs_url(void) { pthread_once(&logsOnce, logs_url_make); return logsU; }
const char *crashrep_platform(void) { return PLATFORM; }
const char *crashrep_arch(void) { return ARCH; }
const char *crashrep_form(void) { return FORM; }
int crashrep_available(void) { if (enabled < 0) enabled = SB_CRASH_URL[0] != 0 || getenv("SB_CRASH_DEV") != NULL; return enabled; } /* (SB_CRASH_DEV: development, the reports' machinery on a build without a relay, with SB_STATS_M for the summaries) */

static char *read_file(const char *p, long *n) { FILE *f = fopen(p, "rb"); if (!f) return NULL; fseek(f, 0, SEEK_END); long s = ftell(f); if (s < 0) { fclose(f); return NULL; }
  char *b = malloc((size_t)s + 1); if (!b) { fclose(f); return NULL; } fseek(f, 0, SEEK_SET); size_t g = fread(b, 1, (size_t)s, f); fclose(f); b[g] = 0; if (n) *n = (long)g;
  for (size_t i = 0; i < g; i++) if (!b[i]) b[i] = '\n'; /* (zeros a power cut or a hard kill left in the file: read as line ends, so the text after them is still searched) */
  return b; }
static void write_text(const char *p, const char *t) { char tmp[1300]; snprintf(tmp, sizeof tmp, "%s.tmp", p); FILE *f = fopen(tmp, "wb"); if (!f) return; fputs(t, f); fclose(f); rename(tmp, p); }
/* the reports already made (sent or dropped): their ids, the last 16, one a line */
static int seen_id(const char *id) { char *l = read_file(lastPath, NULL); if (!l) return 0; int hit = 0; for (char *q = l; *q;) { size_t n = strcspn(q, "\n"); if (n == strlen(id) && !strncmp(q, id, n)) { hit = 1; break; } q += n; if (*q) q++; } free(l); return hit; }
static void mark_seen(const char *id) { char *l = read_file(lastPath, NULL); char out[16 * 64] = ""; size_t o = 0; int lines = 0; if (l) { for (char *q = l; *q; q++) if (*q == '\n') lines++; if (l[0] && l[strlen(l) - 1] != '\n') lines++; }
  if (l) { char *q = l; for (int skip = lines - 15; skip > 0 && *q; skip--) { q += strcspn(q, "\n"); if (*q) q++; } o = (size_t)snprintf(out, sizeof out, "%s", q); if (o && out[o - 1] != '\n' && o + 1 < sizeof out) out[o++] = '\n', out[o] = 0; }
  if (o < sizeof out) snprintf(out + o, sizeof out - o, "%s\n", id); write_text(lastPath, out); free(l); }
static void meta_save(void) { char m[400]; snprintf(m, sizeof m, "at %lld\nearly %d\ntries %d\nsig %s\nline %s\nkind %s\n", at, early, tries, sig, crashLine, kind); write_text(pendMeta, m); }
static int meta_load(void) {
  char *m = read_file(pendMeta, NULL); if (!m) return 0; at = 0; early = 0; tries = 0; sig[0] = crashLine[0] = 0; snprintf(kind, sizeof kind, "crash");
  for (char *l = m; l && *l;) { char *e = strchr(l, '\n'); if (e) *e = 0;
    if (!strncmp(l, "at ", 3)) at = atoll(l + 3); else if (!strncmp(l, "early ", 6)) early = atoi(l + 6); else if (!strncmp(l, "tries ", 6)) tries = atoi(l + 6);
    else if (!strncmp(l, "sig ", 4)) snprintf(sig, sizeof sig, "%s", l + 4); else if (!strncmp(l, "line ", 5)) snprintf(crashLine, sizeof crashLine, "%s", l + 5); else if (!strncmp(l, "kind ", 5)) snprintf(kind, sizeof kind, "%s", l + 5);
    l = e ? e + 1 : NULL; }
  free(m); return 1; }
static void drop(const char *why) { /* the report goes: sent, refused, or given up */
  if (crashLine[0]) mark_seen(crashLine); remove(pendTxt); remove(pendMeta); fprintf(stderr, "[crashrep] %s\n", why); }
static int pending(void) { struct stat st; return !stat(pendTxt, &st) && !stat(pendMeta, &st); }

/* seconds since the epoch of a kept line's time (2026-11-19T22:10:03.123Z ...); 0 if it has none */
static long long line_time(const char *l) {
  int Y, M, D, h, m, s; if (sscanf(l, "%4d-%2d-%2dT%2d:%2d:%2d", &Y, &M, &D, &h, &m, &s) != 6) return 0;
  struct tm tm; memset(&tm, 0, sizeof tm); tm.tm_year = Y - 1900; tm.tm_mon = M - 1; tm.tm_mday = D; tm.tm_hour = h; tm.tm_min = m; tm.tm_sec = s;
  return (long long)timegm(&tm); }
static const char *line_start(const char *base, const char *p) { while (p > base && p[-1] != '\n') p--; return p; }

/* where it crashed, readable without opening the report (it groups them): the first address in the app's own code
   (the crash's own, then its caller's, then the calls on its stack), as library + offset; else the library it was in */
/* where a crash record starts: a signal (14 is a timed end asked for in development), a Java crash (Android's own
   handler writes "[crash] java <exception class>: ..."), a freeze (a watchdog writes "[crash] freeze <what>") */
static int rec_start(const char *q) { if (!strncmp(q, "[crash] signal ", 15)) return atoi(q + 15) != 14; return !strncmp(q, "[crash] java ", 13) || !strncmp(q, "[crash] freeze", 14); }
static void make_sig_native(const char *rec, char *out, size_t cap);
static void make_sig(const char *rec, char *out, size_t cap) {
  if (!strncmp(rec, "[crash] freeze", 14) && strstr(rec, "[crash] version ")) { char in[72]; make_sig_native(rec, in, sizeof in); snprintf(out, cap, "hang:%s", in); return; } /* (a freeze with the main thread's place: where it was stuck) */
  if (!strncmp(rec, "[crash] freeze", 14)) { const char *p = rec + 14; while (*p == ' ') p++; char w[48]; size_t k = 0; for (; *p && *p != '\n' && *p != ' ' && k + 1 < sizeof w; p++) if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_') w[k++] = *p; w[k] = 0; snprintf(out, cap, "hang:%s", k ? w : "unknown"); return; }
  make_sig_native(rec, out, cap); }
static void make_sig_native(const char *rec, char *out, size_t cap) {
  if (!strncmp(rec, "[crash] java ", 13)) { /* (a Java crash: its exception's class; a freeze: what froze) */
    int java = rec[8] == 'j'; const char *p = rec + (java ? 13 : 14); while (*p == ' ') p++; size_t n = strcspn(p, ": \n"); const char *dot = p; for (const char *q = p; q < p + n; q++) if (*q == '.' || *q == '$') dot = q + 1;
    char w[64]; size_t k = 0; for (const char *q = dot; q < p + n && k + 1 < sizeof w; q++) if ((*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') || (*q >= '0' && *q <= '9') || *q == '_') w[k++] = *q; w[k] = 0;
    snprintf(out, cap, "%s-%s", java ? "java" : "freeze", k ? w : "unknown"); return; }
  typedef struct { unsigned long lo, hi, off; char name[48]; int own; } Map; Map mp[64]; int nm = 0;
  for (const char *p = rec; (p = strstr(p, "[crash] map ")) && nm < 64; p++) {
    unsigned long lo, hi, off; char path[400]; if (sscanf(p + 12, "%lx-%lx r-xp %lx %*s %*s %399s", &lo, &hi, &off, path) != 4) continue;
    const char *b = strrchr(path, '/'); b = b ? b + 1 : path; Map *m = &mp[nm++]; m->lo = lo; m->hi = hi; m->off = off; snprintf(m->name, sizeof m->name, "%s", b);
    m->own = strstr(b, "stremioorigin") || strstr(b, "libsbengine") || strstr(b, "libsbdts") || strstr(b, "libmain"); }
  unsigned long addr[32]; int na = 0; const char *v = strstr(rec, "[crash] version "); unsigned long pc = 0, lr = 0;
  if (v) { const char *q = strstr(v, " pc "); if (q) pc = strtoul(q + 4, NULL, 16); q = strstr(v, " lr "); if (q) lr = strtoul(q + 4, NULL, 16); }
  if (pc) addr[na++] = pc; if (lr) addr[na++] = lr;
  const char *st = strstr(rec, "[crash] stack"); if (st) { st += 13; while (*st && *st != '\n' && na < 32) { char *e; unsigned long a = strtoul(st, &e, 16); if (e == st) break; if (a) addr[na++] = a; st = e; } }
  for (int pass = 0; pass < 2; pass++) for (int i = 0; i < na; i++) for (int k = 0; k < nm; k++)
    if (addr[i] >= mp[k].lo && addr[i] < mp[k].hi && (pass || mp[k].own)) { snprintf(out, cap, "%s+0x%lx", mp[k].name, addr[i] - mp[k].lo + mp[k].off); return; }
  snprintf(out, cap, "%s", pc ? "outside-the-app" : "unknown");
  const char *sg = strstr(rec, "[crash] signal "); if (sg) { size_t l = strlen(out); snprintf(out + l, cap - l, "-sig%d", atoi(sg + 15)); } }

#define LIGHT_BYTES (24 * 1024) /* a hang, a kill, a start: about the last 200 lines */
/* the start stages: where a start is (window, gpu, network, fonts, account, frame), kept in a file until it is up */
void crashrep_stage(const char *name) { if (!dir[0]) return; char p[1300]; snprintf(p, sizeof p, "%s/stage", dir);
  if (!name) { unlink(p); fprintf(stderr, "[start] stage ready\n"); return; } write_text(p, name); fprintf(stderr, "[start] stage %s\n", name); }
/* the last session had no crash or freeze record. A start that never came up (its stage left behind) is a "start"
   report; one that ended without its exit line while playing, short of memory or ended by the system's memory
   killer is a "kill" report. Ended idle with memory to spare: a TV switched off, nothing sent */
static void light_report(const char *f, long n, const char *L, const char *stageLeft) {
  if (!L) return; const char *e = f + n; char k[8] = "", sg[80] = "";
  int exited = strstr(L, "[exit]") != NULL;
  /* the TV went off (or to standby) in this session, and did not come back on: whatever ended it after that is the
     TV's own doing, never reported */
  { const char *pw = NULL; for (const char *q = L; (q = strstr(q, "[life] power: ")); q++) pw = q; if (pw && strncmp(pw + 14, "Active\n", 7) && strncmp(pw + 14, "Active\r", 7)) { fprintf(stderr, "[crashrep] the last session ended with the TV off: nothing to report\n"); return; } }
  const char *hg = NULL; for (const char *q = L; (q = strstr(q, "[hang] no frame")); q++) hg = q;
  if (hg && !exited && !strstr(hg, "[hang] the main thread came back")) { snprintf(k, sizeof k, "hang"); snprintf(sg, sizeof sg, "hang:no-record"); } /* (stuck where its record never came: in the kernel, a driver) */
  else if (stageLeft[0] && !exited) { snprintf(k, sizeof k, "start"); char w[40]; size_t j = 0; for (const char *p = stageLeft; *p && j + 1 < sizeof w; p++) if ((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '-') w[j++] = *p; w[j] = 0; snprintf(sg, sizeof sg, "start:%s", j ? w : "unknown"); }
  else if (!strstr(L, "[exit]")) {
    const char *pl = NULL, *mm = NULL; for (const char *q = L; (q = strstr(q, "[ctx] playing ")); q++) pl = q; for (const char *q = L; (q = strstr(q, "[mem] ")); q++) mm = q;
    char play[24] = "nothing"; if (pl) { const char *p = pl + 14; size_t j = strcspn(p, " \n"); snprintf(play, sizeof play, "%.*s", (int)(j < 23 ? j : 23), p); }
    int playing = strcmp(play, "nothing") != 0, low = 0; if (mm) { const char *fr = strstr(mm, "TV free "); const char *nl = strchr(mm, '\n'); if (fr && (!nl || fr < nl)) low = atoi(fr + 8) > 0 && atoi(fr + 8) < 60; }
    int killer = strstr(L, "Out of memory") || strstr(L, "Killed process") || strstr(L, "memchute") || strstr(L, "lowmemorykiller");
    if (!low && !killer) return; /* (memory to spare: switched off, unplugged, ended by the system; playing alone is no proof) */
    { const char *bh = NULL, *fr = NULL; for (const char *q = L; (q = strstr(q, "[life] ")); q++) { if (!strncmp(q + 7, "behind", 6) || !strncmp(q + 7, "to the back", 11)) bh = q; else if (!strncmp(q + 7, "in front again", 14) || !strncmp(q + 7, "back in front", 13)) fr = q; }
      if (bh && (!fr || fr < bh)) return; /* (an app in the back is ended as its normal life, short of memory most of all: every platform, never a report) */
    } /* (ended while behind: Home then reclaimed, swiped away, switched off, an update; only short of memory is it told) */
    char scr[24] = "unknown"; if (mm) { const char *d = NULL, *nl = strchr(mm, '\n'); for (const char *q = mm; (q = strstr(q, "\xc2\xb7 ")) && (!nl || q < nl); q++) d = q; if (d) { size_t j = strcspn(d + 3, " \n"); snprintf(scr, sizeof scr, "%.*s", (int)(j < 23 ? j : 23), d + 3); } }
    if (playing) snprintf(scr, sizeof scr, "player"); /* (playing: the player, whatever an older memory line named) */
    snprintf(k, sizeof k, "kill"); snprintf(sg, sizeof sg, "kill:%s:%s", scr, play); }
  else return;
  long long tl = 0; const char *t = e; while (t > L && !(tl = line_time(line_start(f, t - 1)))) t = line_start(f, t - 1); /* (its last timed line says when) */
  char id[48]; snprintf(id, sizeof id, "%lld-%s", tl, k); if (seen_id(id)) return;
  const char *from = e - LIGHT_BYTES > L ? line_start(f, e - LIGHT_BYTES) : L;
  char *keep = malloc((size_t)(e - from) + 1); if (!keep) return; memcpy(keep, from, (size_t)(e - from)); keep[e - from] = 0;
  snprintf(kind, sizeof kind, "%s", k); snprintf(sig, sizeof sig, "%s", sg); at = tl ? tl : (long long)time(NULL); early = !strcmp(k, "start"); tries = 0; snprintf(crashLine, sizeof crashLine, "%s", id);
  write_text(pendTxt, keep); meta_save(); free(keep);
  fprintf(stderr, "[crashrep] the last session %s (%s): kept for a report\n", !strcmp(k, "start") ? "never came up" : !strcmp(k, "hang") ? "froze" : "was ended", sg); }
void crashrep_snapshot(const char *dataDir, const char *logPath) {
  if (!crashrep_available()) return;
  snprintf(dir, sizeof dir, "%s/crash", dataDir); mkdir(dir, 0755);
  snprintf(pendTxt, sizeof pendTxt, "%s/pending.txt", dir); snprintf(pendMeta, sizeof pendMeta, "%s/pending.meta", dir); snprintf(lastPath, sizeof lastPath, "%s/last", dir);
  /* the start that never came up: the stage it was at, left behind (the new start writes its own) */
  char stagePath[1300], stageLeft[40] = ""; snprintf(stagePath, sizeof stagePath, "%s/stage", dir); { char *sg = read_file(stagePath, NULL); if (sg) { snprintf(stageLeft, sizeof stageLeft, "%.*s", (int)strcspn(sg, "\n"), sg); free(sg); unlink(stagePath); } }
  if (pending()) return; /* (one waits already: the newer crash has its own record in the log, and comes next) */
  long n = 0; char *f = read_file(logPath, &n); if (!f) return;
  /* the last crash record in the kept log (the last session's, or one still not taken) */
  const char *c = NULL; for (const char *q = f; (q = strstr(q, "[crash] ")); q++) if (rec_start(q)) c = q; /* (a signal but 14, a timed end asked for in development; a Java crash; a freeze) */
  /* the last session's first line: a record in it is reported (a crash, a freeze); none, and its start left a stage or
     it ended without its exit line in the wrong moment, a light report instead (start, kill) */
  const char *L = NULL; for (const char *q = f; (q = strstr(q, "[start] ")); q++) { const char *e = strchr(q, '\n'); if (strstr(q, " MB of RAM") && (!e || strstr(q, " MB of RAM") < e)) L = line_start(f, q); }
  if (!c || (L && c < L)) { light_report(f, n, L, stageLeft);
    const char *L2 = NULL; for (const char *q = f; (q = strstr(q, "[start] ")) && q < L; q++) { const char *e = strchr(q, '\n'); if (strstr(q, " MB of RAM") && (!e || strstr(q, " MB of RAM") < e) && line_start(f, q) < L) L2 = line_start(f, q); }
    if (!c || pending() || !L2 || c < L2) { free(f); return; } } /* (the last session's own word first; else a record of the session before it, if it waited behind another report and was never taken) */
  snprintf(kind, sizeof kind, "%s", !strncmp(c, "[crash] freeze", 14) ? "hang" : "crash");
  /* the crash record is written raw from the signal handler, with no time: the last timed line before it says when */
  const char *cl = line_start(f, c), *tl = cl; long long tc = 0;
  while (tl > f && !(tc = line_time(tl))) tl = line_start(f, tl - 1);
  const char *end = strchr(c, '\n'); /* the record: its "[crash]" lines, written one after the other (the next session's lines never) */
  while (end && !strncmp(end + 1, "[crash] ", 8) && !rec_start(end + 1)) end = strchr(end + 1, '\n');
  if (!end) end = f + n;
  unsigned long hsh = 5381; for (const char *q = c; q < end; q++) hsh = hsh * 33 + (unsigned char)*q; /* (its record alone: addresses differ crash to crash, and what came after it never counts) */
  char id[40]; snprintf(id, sizeof id, "%lld-%lx", tc, hsh & 0xffffffUL); /* (when, and its record: one crash, one id, wherever the log's rotation leaves it) */
  if (seen_id(id)) { free(f); return; }
  /* its session's first line ("[start] N MB of RAM"), for how soon it came; the lines kept: from KEEP_BYTES before it to the end of its record */
  const char *ss = NULL; for (const char *q = f; (q = strstr(q, "[start] ")) && q < c; q++) if (strstr(q, " MB of RAM") && strstr(q, " MB of RAM") < strchr(q, '\n')) ss = q;
  long long ts = ss ? line_time(line_start(f, ss)) : 0;
  long kb = !strcmp(kind, "hang") ? LIGHT_BYTES : KEEP_BYTES; /* (a freeze: about the last 200 lines) */
  const char *from = c - kb > f ? line_start(f, c - kb) : f; if (ss && line_start(f, ss) > from) from = line_start(f, ss);
  /* the network as last told before the crash, even when that line came before the lines kept (it is told once, at the start and on a change) */
  /* and every other context line ("[ctx] <topic>", "[audio] out") as last told before the lines kept: the TV, its sound, storage, a conversion */
  const char *cl2[CTX_N + 2]; size_t cw[CTX_N + 2]; int ncl = 0;
  for (const char *q = f; q < from && (q = strstr(q, "[ctx] ")) && q < from; q++) { const char *w = q + 6; size_t wl = strcspn(w, " \n"); if (!wl || wl >= 16) continue; /* (what was playing too: its summary line reads it from these) */
    int j = 0; while (j < ncl && !(cw[j] == wl && !strncmp(cl2[j] + 6, w, wl))) j++; if (j == ncl) { if (ncl >= CTX_N) continue; ncl++; cw[j] = wl; } cl2[j] = q; }
  { const char *ao = NULL; for (const char *q = f; (q = strstr(q, "[audio] out: ")) && q < from; q++) ao = q; if (ao && ncl < CTX_N + 2) { cl2[ncl] = ao; cw[ncl] = 0; ncl++; } }
  size_t nll = 0; for (int j = 0; j < ncl; j++) nll += strcspn(line_start(f, cl2[j]), "\n") + 1;
  char *keep = malloc(nll + (size_t)(end - from) + 2); if (!keep) { free(f); return; }
  { size_t o = 0; for (int j = 0; j < ncl; j++) { const char *ls = line_start(f, cl2[j]); size_t l = strcspn(ls, "\n") + 1; memcpy(keep + o, ls, l); o += l; } }
  memcpy(keep + nll, from, (size_t)(end - from)); keep[nll + (end - from)] = 0;
  make_sig(c, sig, sizeof sig); at = tc ? tc : (long long)time(NULL); early = tc && ts && tc - ts <= EARLY_S; tries = 0; snprintf(crashLine, sizeof crashLine, "%s", id);
  write_text(pendTxt, keep); meta_save(); free(keep); free(f);
  fprintf(stderr, "[crashrep] the last session %s (%s%s): kept for a report\n", !strcmp(kind, "hang") ? "froze" : "crashed", sig, early ? ", at its start" : "");
}

/* what the crashed session's own lines say about the moment: when, the screen and memory (its last "[mem]" line:
   "... app N MB (swap) · TV free N MB ... · <screen>"), what was playing (its last "[ctx] playing" line: kind,
   picture and sound, torrent or direct; never a title), the network as last told ("[ctx] net"), and this device's language */
static const char *last_of(const char *t, const char *tag) { const char *r = NULL; for (const char *q = t; (q = strstr(q, tag)); q++) r = q; return r; }
static void crash_context(const char *t, char *out, size_t cap) {
  char when[40] = "?"; if (at > 0) { time_t tt = (time_t)at; struct tm tm; gmtime_r(&tt, &tm); strftime(when, sizeof when, "%Y-%m-%dT%H:%M:%SZ", &tm); }
  char mem[200] = "?", scr[40] = "?", play[200] = "nothing", net[80] = "?";
  const char *m = last_of(t, "[mem] "); if (m) { size_t l = strcspn(m + 6, "\n"); snprintf(mem, sizeof mem, "%.*s", (int)(l < 190 ? l : 190), m + 6); const char *d = NULL; for (const char *q = mem; (q = strstr(q, "\xc2\xb7 ")); q++) d = q; if (d) snprintf(scr, sizeof scr, "%s", d + 3); }
  const char *p = last_of(t, "[ctx] playing "); if (p) { size_t l = strcspn(p + 14, "\n"); snprintf(play, sizeof play, "%.*s", (int)(l < 190 ? l : 190), p + 14); }
  const char *nt = last_of(t, "[ctx] net"); if (nt) { nt += 9; while (*nt == ':' || *nt == ' ') nt++; size_t l = strcspn(nt, "\n"); snprintf(net, sizeof net, "%.*s", (int)(l < 70 ? l : 70), nt); }
  else if (strcmp(crashrep_net(), "?")) snprintf(net, sizeof net, "%s (now)", crashrep_net()); /* (none in what was kept: the network as it is when sent, said so; from Android TV) */ /* ("[ctx] net wifi" or "[ctx] net: wifi") */
  int k = snprintf(out, cap, "when %s\nscreen %s\nmemory %s\nplaying %s\nnetwork %s\nlanguage %s\n", when, scr, mem, play, net, i18n_lang());
  /* the latest of each context topic before it (tv, audio, storage, conv, film): how this TV and its setup handle what played */
  const char *tops[CTX_N]; size_t tl[CTX_N]; int ntp = 0;
  for (const char *q = t; (q = strstr(q, "[ctx] ")); q++) { const char *w = q + 6; size_t wl = strcspn(w, " \n"); if (!wl || wl >= 16 || (wl == 3 && !strncmp(w, "net", 3)) || (wl == 7 && !strncmp(w, "playing", 7))) continue;
    int j = 0; while (j < ntp && !(tl[j] == wl && !strncmp(tops[j] + 6, w, wl))) j++; if (j == ntp) { if (ntp >= CTX_N) continue; ntp++; tl[j] = wl; } tops[j] = q; }
  for (int j = 0; j < ntp && k > 0 && (size_t)k + 1 < cap; j++) { size_t l = strcspn(tops[j] + 6, "\n"); int w = snprintf(out + k, cap - (size_t)k, "%.*s\n", (int)(l < 360 ? l : 360), tops[j] + 6); if (w < 0) break; k += w; } }
/* the report: what it is, then the crash as the log kept it; scrubbed as a share is, sealed to the developer's key */
static char *make_body(char code[5]) {
  char *t = read_file(pendTxt, NULL); if (!t) return NULL;
  size_t n = strlen(t) + 3200; char *all = malloc(n); if (!all) { free(t); return NULL; }
  char ctx[2600]; crash_context(t, ctx, sizeof ctx);
  snprintf(all, n, "Stremio Origin %s report\napp %s (build %.12s) %s %s\n%s\nsignature %s\n%s\n== the %s ==\n%s", kind, update_current(), applog_build_id(), PLATFORM, ARCH, plat_device_name(), sig, ctx, kind, t); free(t);
  char *s = logscrub_share(all); free(all); if (!s) return NULL;
  unsigned char pub[65]; char *sealed = NULL;
  if (logseal_code(code) && logseal_unb64(applog_pubkey(), pub, sizeof pub) == 65) sealed = logseal_seal(code, pub, s, strlen(s));
  free(s); return sealed; }
static void clean(char *s, size_t cap, const char *v) { size_t k = 0; for (const char *p = v; *p && k + 1 < cap; p++) if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || strchr(".+-_ ", *p)) s[k++] = *p; s[k] = 0; }
static void *send_job(void *arg) {
  (void)arg; pthread_mutex_lock(&mu); int ok = meta_load(); if (ok) { tries++; meta_save(); } pthread_mutex_unlock(&mu); /* (the try counted before it is made: one that kills the app still counts) */
  int status = 0; char code[5] = "";
  if (ok) { char *body = make_body(code);
    if (body) { char h[12][160], ver[32], dev[64], sg[80], os[48]; applog_os_label(os, sizeof os); clean(ver, sizeof ver, update_current()); clean(dev, sizeof dev, plat_device_name()); { size_t k = 0; for (const char *p = sig; *p && k + 1 < sizeof sg; p++) if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || strchr(".+-_:", *p)) sg[k++] = *p; sg[k] = 0; } /* (a signature keeps its kind's colon: hang:, kill:, start:) */
      snprintf(h[0], 160, "Content-Type: text/plain"); snprintf(h[1], 160, "X-SB-App: stremio-origin"); snprintf(h[2], 160, "X-SB-Platform: %s", PLATFORM);
      snprintf(h[3], 160, "X-SB-Version: %s", ver); snprintf(h[4], 160, "X-SB-Build: %.12s", applog_build_id()); snprintf(h[5], 160, "X-SB-Sig: %s", sg);
      snprintf(h[6], 160, "X-SB-Code: %s", code); snprintf(h[7], 160, "X-SB-Device: %s", dev);
      snprintf(h[8], 160, "X-SB-OS: %s", os); snprintf(h[9], 160, "X-SB-Arch: %s", ARCH); snprintf(h[10], 160, "X-SB-Form: %s", FORM);
      snprintf(h[11], 160, "X-SB-Kind: %s", kind);
      const char *hp[13] = { h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], h[8], h[9], h[10], h[11], NULL };
      status = net_post_sync(SB_CRASH_URL, hp, body, strlen(body), 15000); free(body); } }
  pthread_mutex_lock(&mu);
  if (!ok) ;
  else if (status >= 200 && status < 300) drop("report sent");
  else if (status == 410) { char p[1300]; snprintf(p, sizeof p, "%s/off-%s", dir, update_current()); write_text(p, "1"); drop("the relay takes no reports from this version: dropped"); }
  else if ((status == 0 || status == 429 || status >= 500) && (long long)time(NULL) - at <= MAX_AGE) { if (tries > 0) tries--; meta_save(); fprintf(stderr, "[crashrep] not taken now (%d): again at the next start, not counted as a try\n", status); } /* (the relay full or busy, no network: only the 7 days end it) */
  else if (tries >= TRIES || (long long)time(NULL) - at > MAX_AGE) drop(status ? "not taken by the relay: given up" : "not sent: given up");
  else fprintf(stderr, "[crashrep] not sent (%d): tried again at the next start\n", status);
  sending = 0; done = 1; pthread_mutex_unlock(&mu); return NULL; }
static int send_now(void) { pthread_mutex_lock(&mu); int go = !sending && !done; if (go) sending = 1; pthread_mutex_unlock(&mu); if (!go) return 0;
  pthread_t t; if (pthread_create(&t, NULL, send_job, NULL)) { pthread_mutex_lock(&mu); sending = 0; pthread_mutex_unlock(&mu); return 0; } pthread_detach(t); return 1; }
static int stopped_version(void) { char p[1300]; snprintf(p, sizeof p, "%s/off-%s", dir, update_current()); struct stat st; return !stat(p, &st); }
/* SB_SUMMARIES: device reports and crash reports on by default under one switch, "Send crash and device reports"
   (Settings > About), no notice (1, the default); 0 builds crash reports asked first and no device reports */
#ifndef SB_SUMMARIES
#define SB_SUMMARIES 1 /* (on: the owner's design ships, 2026-12-01; the privacy page and the relay's /m are gates for the push, not for the build) */
#endif
#ifndef SB_RELEASE
#define SB_RELEASE 0
#endif
/* on in this build: SB_SUMMARIES, or (development builds only, never a release) SB_SUMMARIES_DEV=1 for the tests */
static int summ(void) { static int v = -1; if (v < 0) v = SB_SUMMARIES || (!SB_RELEASE && getenv("SB_SUMMARIES_DEV") && strcmp(getenv("SB_SUMMARIES_DEV"), "0")); return v; }
static const char *consent(void) { return store_get("crashReports", summ() ? "true" : ""); } /* ("": asked first, the card) */
/* crash reports and device reports are on from the first start, their switches in Settings > About (no notice) */
static int notice_seen(void) { return 1; } /* (no notice: the owner, 2026-12-01: "a setting on by default in the app is enough") */ /* (without summaries: no notice, crash reports go once agreed to, as before) */

/* the network as the TV tells it (webOS: its connection manager, answering again on every change): one line in the
   log when it changes ("[ctx] net wifi, online"), for a crash report's context and Share logs; nothing off webOS */
static char netNow[48] = "?"; /* (the last told: Share logs' header says it too) */
static struct { char topic[16], text[360]; } ctxT[CTX_N]; static int ctxN; static pthread_mutex_t ctxMu = PTHREAD_MUTEX_INITIALIZER;
void crashrep_ctx(const char *topic, const char *fmt, ...) { char t[360]; va_list ap; va_start(ap, fmt); vsnprintf(t, sizeof t, fmt, ap); va_end(ap);
  if (!topic || !*topic) return; pthread_mutex_lock(&ctxMu); int i = 0; while (i < ctxN && strcmp(ctxT[i].topic, topic)) i++;
  if (i == ctxN) { if (ctxN >= CTX_N) { pthread_mutex_unlock(&ctxMu); return; } snprintf(ctxT[i].topic, sizeof ctxT[i].topic, "%s", topic); ctxT[i].text[0] = 0; ctxN++; }
  int same = !strcmp(ctxT[i].text, t); if (!same) snprintf(ctxT[i].text, sizeof ctxT[i].text, "%s", t); pthread_mutex_unlock(&ctxMu);
  if (!same) fprintf(stderr, "[ctx] %s %s\n", topic, t); }
void crashrep_ctx_soft(const char *topic, const char *fmt, ...) { int has = 0; pthread_mutex_lock(&ctxMu); for (int i = 0; i < ctxN; i++) if (!strcmp(ctxT[i].topic, topic)) has = 1; pthread_mutex_unlock(&ctxMu);
  if (has) return; char t[360]; va_list ap; va_start(ap, fmt); vsnprintf(t, sizeof t, fmt, ap); va_end(ap); crashrep_ctx(topic, "%s", t); } /* (only while the topic has no line: a film's own stays) */
__attribute__((weak)) void best_ctx(void) {} /* (core/best.c: the TV's lines; none in a test without it) */
int crashrep_ctx_dump(char *out, size_t cap) { size_t k = 0; if (!cap) return 0; out[0] = 0;
  char netCp[48];
  pthread_mutex_lock(&ctxMu); for (int i = 0; i < ctxN && k + 1 < cap; i++) { int w = snprintf(out + k, cap - k, "%s %s\n", ctxT[i].topic, ctxT[i].text); if (w < 0) break; k += (size_t)w; if (k >= cap) { k = cap - 1; break; } } snprintf(netCp, sizeof netCp, "%s", netNow); pthread_mutex_unlock(&ctxMu);
  if (k + 1 < cap) { int w = snprintf(out + k, cap - k, "net %s\n", netCp); if (w > 0) k += (size_t)w; if (k >= cap) k = cap - 1; } return (int)k; }
const char *crashrep_net(void) { return netNow; }
/* the network as the platform tells it ("ethernet, online", "wifi, no internet", "none, ?"): webOS's answer below; a
   platform watching its own (Samsung's net_watch) calls it too. One "[ctx] net" line when it changes */
void crashrep_set_net(const char *now) {
  if (!now || !*now) return;
  pthread_mutex_lock(&ctxMu);
  int same = !strcmp(now, netNow);
  if (!same) snprintf(netNow, sizeof netNow, "%s", now);
  pthread_mutex_unlock(&ctxMu);
  if (!same) fprintf(stderr, "[ctx] net %s\n", now);
}
static void on_net(const char *payload, void *ud) { (void)ud; static char last[48];
  cJSON *j = cJSON_Parse(payload); if (!j) return;
  const cJSON *w = cJSON_GetObjectItemCaseSensitive(j, "wired"), *f = cJSON_GetObjectItemCaseSensitive(j, "wifi"), *on = cJSON_GetObjectItemCaseSensitive(j, "isInternetConnectionAvailable");
  const cJSON *ws = cJSON_GetObjectItemCaseSensitive(w, "state"), *fs = cJSON_GetObjectItemCaseSensitive(f, "state");
  int wired = cJSON_IsString(ws) && !strcmp(ws->valuestring, "connected"), wifi = cJSON_IsString(fs) && !strcmp(fs->valuestring, "connected");
  char now[48]; snprintf(now, sizeof now, "%s, %s", wired ? "ethernet" : wifi ? "wifi" : "none", cJSON_IsBool(on) ? (cJSON_IsTrue(on) ? "online" : "no internet") : "?");
  crashrep_set_net(now); (void)last; cJSON_Delete(j); }
/* the TV's power state (webOS: Active, Active Standby, Screen Off, Suspend...), one line when it changes. Anything but
   Active: the screen is off or going off, so nothing is watched for a freeze (crashrep_power_on), and a session that
   ends after it ended with the TV (never a kill, a start or a freeze report: light_report) */
static int powerOff;
int crashrep_power_on(void) { return !__atomic_load_n(&powerOff, __ATOMIC_ACQUIRE); }
void crashrep_power(const char *state) { static char last[32]; /* (one caller per platform: webOS's answer below, Android TV's screen on/off) */
  if (!state || !strcmp(state, last)) return; snprintf(last, sizeof last, "%.31s", state); __atomic_store_n(&powerOff, strcmp(last, "Active") != 0, __ATOMIC_RELEASE); fprintf(stderr, "[life] power: %s\n", last); }
static void on_power(const char *payload, void *ud) { (void)ud; cJSON *j = cJSON_Parse(payload); if (!j) return;
  const cJSON *st = cJSON_GetObjectItemCaseSensitive(j, "state");
  if (cJSON_IsString(st)) crashrep_power(st->valuestring);
  cJSON_Delete(j); }
/* where the sound goes, as the TV tells it (webOS: its sound settings, answering again on a change): one line when it
   changes, "[audio] out: ARC, passthrough yes"; nothing where the platform does not say */
static void on_sound(const char *payload, void *ud) { (void)ud; static char last[96]; cJSON *j = cJSON_Parse(payload); if (!j) return;
  const cJSON *st = cJSON_GetObjectItemCaseSensitive(j, "settings"); if (!st) st = j;
  const cJSON *o = cJSON_GetObjectItemCaseSensitive(st, "soundOutput"), *d = cJSON_GetObjectItemCaseSensitive(st, "digitalSoundOutput");
  if (!cJSON_IsString(d)) d = cJSON_GetObjectItemCaseSensitive(st, "soundOutputDigital"); /* (the name older sets use: a 2018 LG answers only to this one) */
  if (cJSON_IsString(o)) { const char *v = o->valuestring, *nm = !strcmp(v, "tv_speaker") ? "TV speakers" : strstr(v, "arc") ? "ARC/eARC" : strstr(v, "optical") ? "optical" : strstr(v, "bt_") ? "Bluetooth" : strstr(v, "headphone") ? "headphones" : v;
    const char *pt = cJSON_IsString(d) ? (!strcasecmp(d->valuestring, "passThrough") ? "yes" : !strcasecmp(d->valuestring, "pcm") ? "no" : d->valuestring) : "?";
    char now[96]; snprintf(now, sizeof now, "%s, passthrough %s", nm, pt); if (strcmp(now, last)) { snprintf(last, sizeof last, "%s", now); fprintf(stderr, "[audio] out: %s\n", now); }
    crashrep_ctx("audio", "out %s (%s), digital %s, passthrough %s", nm, v, cJSON_IsString(d) ? d->valuestring : "?", pt); }
  cJSON_Delete(j); }
void crashrep_start(void) {
  startTicks = SDL_GetTicks();
  { int has = 0; pthread_mutex_lock(&ctxMu); for (int i = 0; i < ctxN; i++) if (!strcmp(ctxT[i].topic, "audio")) has = 1; pthread_mutex_unlock(&ctxMu);
    if (!has) crashrep_ctx("audio", "out ?, digital ?, passthrough ?"); } /* (always an audio line: the platform's own answer replaces it) */
  best_ctx(); /* (the TV's lines from the start, from what the last probe kept: a summary from the menus has them too) */
  { static int sndOn; if (!sndOn) { sndOn = 1; plat_luna_subscribe("luna://com.webos.settingsservice/getSystemSettings", "{\"category\":\"sound\",\"keys\":[\"soundOutput\",\"digitalSoundOutput\",\"soundOutputDigital\"],\"subscribe\":true}", on_sound, NULL); } }
  { static int pwOn; if (!pwOn) { pwOn = 1; plat_luna_subscribe("luna://com.webos.service.tvpower/power/getPowerState", "{\"subscribe\":true}", on_power, NULL); } }
  { static int netOn; if (!netOn) { netOn = 1; plat_luna_subscribe("luna://com.webos.service.connectionmanager/getStatus", "{\"subscribe\":true}", on_net, NULL); } }
  if (!crashrep_available() || !dir[0] || !pending()) return;
  pthread_mutex_lock(&mu); int ok = meta_load(); pthread_mutex_unlock(&mu); if (!ok) return;
  if (stopped_version()) { drop("the relay takes no reports from this version: dropped"); return; }
  if (!strcmp(consent(), "false")) { drop("reports are off: dropped"); return; }
  if (strcmp(consent(), "true") || !early || !notice_seen()) return; /* (not asked yet: the card asks once the app runs; a later crash: sent once it runs) */
  /* it died at start: sent now, before the window (the next start may die the same way), waiting 3 s at most */
  char ca[1100]; snprintf(ca, sizeof ca, "%s/cacert.pem", plat_asset_dir()); net_init(ca);
  fprintf(stderr, "[crashrep] it ended at its start: the report goes first\n");
  if (!send_now()) return; for (int i = 0; i < 60; i++) { pthread_mutex_lock(&mu); int busy = sending; pthread_mutex_unlock(&mu); if (!busy) break; SDL_Delay(50); }
}
/* ---- playback summaries: one a day for a TV, and nothing that touches playback (the owner's hard rule). At a film's
   end (or a conversion that failed) the latest context lines (crashrep_ctx: the TV, its sound, storage, conversions, the
   film's run; Dolby Vision and DTS always) are kept as the day's one summary, a small file; a film with trouble (a
   conversion that failed, the relay failing, stalls) takes its place while it hasn't gone. It is posted to the relay's
   /m on a background thread at the lowest priority, 5 minutes after the film closed and only while nothing plays (else
   at the next start), once that day; anonymous (no title, address or account), 4 KB at most; kept 3 days while the
   relay can't take it. Settings > About > Help improve playback ("playStats", on) */
static int stats_on(void) { return summ() && strcmp(consent(), "false") != 0; } /* (the one switch: "Send crash and device reports", crashReports) */
int crashrep_summaries_built(void) { return summ(); }
static const char *statsU = ""; static pthread_once_t statsOnce = PTHREAD_ONCE_INIT;
static void stats_url_make(void) { static char u[300]; { const char *dev = getenv("SB_STATS_M"); /* (development: a local server) */
    if (dev) snprintf(u, sizeof u, "%s", dev);
    else if (!getenv("SB_LOGS_RELAY")) { if (crashUrl[0]) { snprintf(u, sizeof u, "%s", crashUrl); size_t n = strlen(u); if (n >= 2 && !strcmp(u + n - 2, "/r")) u[n - 1] = 'm'; else u[0] = 0; } } }
  statsU = u; }
static const char *stats_url(void) { pthread_once(&statsOnce, stats_url_make); return statsU; }
static char statsPath[1200]; static int statsBusy, perfSent; /* (perfSent: a report went, the store keys and perf counters update on the main thread) */ static double statsAt; static int filmW;
__attribute__((weak)) int player_busy(void) { return 0; } /* (screens/player.c: a film playing) */
static void stats_today(char *day, size_t n) { time_t t = time(NULL); struct tm tm; gmtime_r(&t, &tm); strftime(day, n, "%Y-%m-%d", &tm); }
static void stats_path(void) { if (!statsPath[0] && dir[0]) snprintf(statsPath, sizeof statsPath, "%s/summary.txt", dir); }
void crashrep_film_weight(int w) { filmW = w < 0 ? 0 : w; }
/* ---- performance for the reports ("[ctx] perf"): every second's frame rate against the display's own, menus apart
   from films (in a film the TV draws the picture itself: the app's rate is its controls'), the memory high and low
   water, and a sustained low frame rate in the menus (under 75 % of the display's rate for 10 s, from 30 s after the
   start): that sends a summary of its own, once a day beyond the daily one. Counted since the last summary kept */
/* (a hiccup: any second under 35 fps, the real rate, from 30 s after the start; menus and films alike, counters only) */
#define HICCUP_FPS 35
static struct { int sec[2][3], worst[2], episodes, epSec, rssPeak, freeLow, tot, hic[2], hicLow, hicLen, hicFilm; double target; char worstAt[16], epAt[16], hicAt[16], note[120]; } PFm = { .worst = { 999, 999 }, .freeLow = -1, .hicLow = 999 };
static int lowRun, perfAlert, hicRun, hicRunLow, filmHic;
static void perf_line(void) { int m = PFm.sec[0][0] + PFm.sec[0][1] + PFm.sec[0][2], f = PFm.sec[1][0] + PFm.sec[1][1] + PFm.sec[1][2]; char a[80] = "menus no time", b[64] = "films no time", h[96] = "no hiccup", e[64] = "", mm[80] = "memory ?";
  if (m) snprintf(a, sizeof a, "menus %d/%d/%d%% (worst %d on %s)", PFm.sec[0][0] * 100 / m, PFm.sec[0][1] * 100 / m, PFm.sec[0][2] * 100 / m, PFm.worst[0], PFm.worstAt[0] ? PFm.worstAt : "?");
  if (f) snprintf(b, sizeof b, "films %d/%d/%d%% (worst %d)", PFm.sec[1][0] * 100 / f, PFm.sec[1][1] * 100 / f, PFm.sec[1][2] * 100 / f, PFm.worst[1]);
  if (PFm.hic[0] + PFm.hic[1]) snprintf(h, sizeof h, "hiccups under %d fps: %d in menus, %d in films, the worst %d fps for %d s on %s", HICCUP_FPS, PFm.hic[0], PFm.hic[1], PFm.hicLow, PFm.hicLen, PFm.hicAt);
  if (PFm.episodes) snprintf(e, sizeof e, " \xc2\xb7 low runs %d, the longest %d s on %s", PFm.episodes, PFm.epSec, PFm.epAt);
  if (PFm.rssPeak > 0) { char tf[32] = "?"; if (PFm.tot > 0 && PFm.freeLow >= 0) snprintf(tf, sizeof tf, "%d/%d MB", PFm.freeLow, PFm.tot); snprintf(mm, sizeof mm, "memory app peak %d MB, TV free low %s", PFm.rssPeak, tf); } /* (a system that doesn't say: ?) */
  crashrep_ctx("perf", "display %.0f fps \xc2\xb7 smooth/slowed/low: %s, %s \xc2\xb7 %s%s \xc2\xb7 %s%s%s", PFm.target, a, b, h, e, mm, PFm.note[0] ? " \xc2\xb7 " : "", PFm.note); }
static void perf_reset(void) { memset(&PFm, 0, sizeof PFm); PFm.worst[0] = PFm.worst[1] = 999; PFm.freeLow = -1; PFm.hicLow = 999; filmHic = 0; }
void crashrep_perf_note(const char *note) { snprintf(PFm.note, sizeof PFm.note, "%s", note ? note : ""); }
void crashrep_perf_mem(int rss, int freeMb, int totMb) { if (rss > PFm.rssPeak) PFm.rssPeak = rss; if (freeMb >= 0 && (PFm.freeLow < 0 || freeMb < PFm.freeLow)) PFm.freeLow = freeMb; if (totMb > 0) PFm.tot = totMb; }
static void hiccup_end(int film, const char *screen) { /* the rate is back: one hiccup counted (its lowest, how long, where) */
  PFm.hic[film ? 1 : 0]++; if (hicRunLow < PFm.hicLow || (hicRunLow == PFm.hicLow && hicRun > PFm.hicLen)) { PFm.hicLow = hicRunLow; PFm.hicLen = hicRun; snprintf(PFm.hicAt, sizeof PFm.hicAt, "%s", film ? "a film" : screen ? screen : "?"); }
  fprintf(stderr, "[perf] a hiccup: %d fps at the lowest, %d s, %s\n", hicRunLow, hicRun, film ? "in a film" : screen ? screen : "?");
  if (film) filmHic = 1; /* (in a film: nothing kept now, the film's own report at its end is the extra) */
  else { perfAlert = 1; extern void crashrep_perf_alert(void); crashrep_perf_alert(); } } /* (in the menus: its report now, the rate back) */
void crashrep_perf_second(int fps, double target, int film, const char *screen) {
  if (target <= 0 || fps <= 0 || !crashrep_power_on()) return; PFm.target = target; int c = fps >= target * 0.9 ? 0 : fps >= target * 0.75 ? 1 : 2;
  PFm.sec[film ? 1 : 0][c]++; if (fps < PFm.worst[film ? 1 : 0]) { PFm.worst[film ? 1 : 0] = fps; if (!film) snprintf(PFm.worstAt, sizeof PFm.worstAt, "%s", screen ? screen : "?"); }
  if (SDL_GetTicks() - startTicks < 30000) { lowRun = hicRun = 0; return; } /* (the start's own loading never counts) */
  /* a hiccup: under 35 fps (the real rate, whatever the display's), counted until it comes back up */
  if (fps < HICCUP_FPS) { if (!hicRun || fps < hicRunLow) hicRunLow = fps; hicRun++; if (hicRun == 30 && !film) hiccup_end(film, screen), hicRun = -1000000; } /* (still low 30 s on in the menus: counted and reported now) */
  else { if (hicRun > 0) hiccup_end(film, screen); hicRun = 0; }
  if (film) { lowRun = 0; return; }
  if (c == 2) { if (++lowRun == 10) { PFm.episodes++; snprintf(PFm.epAt, sizeof PFm.epAt, "%s", screen ? screen : "?"); fprintf(stderr, "[perf] low frame rate on %s: %d fps against %.0f for 10 s\n", PFm.epAt, fps, target); }
    if (lowRun >= 10 && lowRun > PFm.epSec) PFm.epSec = lowRun; }
  else lowRun = 0; }
int crashrep_film_hiccup(void) { return filmHic; } /* (a hiccup during the film that just closed: its report is the day's extra) */
static void keep_summary(int w, int alert);
void crashrep_film_end(void) { int w = filmW; filmW = 0; int a = filmHic; if (a) w += 2000; keep_summary(w, a); }
void crashrep_perf_alert(void) { if (!perfAlert) return; perfAlert = 0; keep_summary(2000, 1); } /* a hiccup or a long low rate in the menus: a report of its own */
static void keep_summary(int w, int alert) {
  if (!dir[0] || !stats_on() || !notice_seen() || !stats_url()[0]) return;
  char day[16]; stats_today(day, sizeof day); int sentToday = !strcmp(store_get("statsSent", ""), day);
  if (sentToday && (!alert || !strcmp(store_get("statsExtra", ""), day))) return; /* (today's went already; a low frame rate may send one more, once) */
  stats_path(); struct stat st; int have = !stat(statsPath, &st);
  if (have && !strcmp(store_get("statsDay", ""), day) && atoi(store_get("statsW", "0")) >= w && !alert) return; /* (today's kept one says as much or more) */
  perf_line(); /* (the performance since the last summary, in this one) */
  /* the relay's contract (tools/crashrelay): 1-10 lines "<topic> <text>", the topics tv, sink, audio, picture, usb,
     storage, conv, film, playing, net once each, a text of 1-300 characters (cut at a whole character), 4 KB in all */
  static char body[4096]; int len = 0; static const char *const TOP[] = { "tv", "sink", "audio", "picture", "usb", "storage", "conv", "film", "playing", "perf" }; /* (with net: 11 lines, the relay's contract) */
  char netCp[48];
  pthread_mutex_lock(&ctxMu);
  for (size_t t = 0; t < sizeof TOP / sizeof TOP[0]; t++) for (int i = 0; i < ctxN; i++) if (!strcmp(ctxT[i].topic, TOP[t]) && ctxT[i].text[0]) {
    size_t l = strlen(ctxT[i].text); if (l > 300) { l = 300; while (l > 0 && ((unsigned char)ctxT[i].text[l] & 0xC0) == 0x80) l--; } /* (never half a character) */
    int wn = snprintf(body + len, sizeof body - (size_t)len, "%s %.*s\n", TOP[t], (int)l, ctxT[i].text); if (wn < 0 || len + wn >= (int)sizeof body) break; len += wn; }
  snprintf(netCp, sizeof netCp, "%s", netNow);
  pthread_mutex_unlock(&ctxMu);
  { int wn = snprintf(body + len, sizeof body - (size_t)len, "net %s\n", netCp[0] ? netCp : "?"); if (wn > 0 && len + wn < (int)sizeof body) len += wn; }
  if (len <= 0) return;
  FILE *f = fopen(statsPath, "wb"); if (!f) return; fwrite(body, 1, (size_t)len, f); fclose(f); /* (a few hundred bytes, as the film closes: never while it plays) */
  char wb[12]; snprintf(wb, sizeof wb, "%d", w); store_set("statsDay", day); store_set("statsW", wb); store_set("statsAlert", alert && sentToday ? day : ""); statsAt = SDL_GetTicks() / 1000.0; /* (the perf counters run on until it has gone: a later report replacing it still says what this one saw) */
  fprintf(stderr, "[stats] today's device report %s (weight %d), sent once nothing plays\n", have ? "replaced" : "kept", w); }
static void *stats_job(void *arg) { (void)arg; plat_thread_background(19); /* (the lowest there is: never in the way of anything) */
  long n = 0; char *body = read_file(statsPath, &n); struct stat st; int old = !stat(statsPath, &st) && time(NULL) - st.st_mtime > 3 * 86400;
  if (!body || n <= 0 || n > 4096 || old) { unlink(statsPath); free(body); __atomic_store_n(&statsBusy, 0, __ATOMIC_RELEASE); return NULL; } /* (three days old: let go) */
  char *s2 = logscrub_share(body); char h[10][160], ver[32], dev[64], os[48], osc[48]; applog_os_label(os, sizeof os); clean(ver, sizeof ver, update_current()); clean(dev, sizeof dev, plat_device_name()); clean(osc, sizeof osc, os);
  snprintf(h[0], 160, "Content-Type: text/plain"); snprintf(h[1], 160, "X-SB-App: stremio-origin"); snprintf(h[2], 160, "X-SB-Platform: %s", PLATFORM); snprintf(h[3], 160, "X-SB-Version: %s", ver);
  snprintf(h[4], 160, "X-SB-Build: %.12s", applog_build_id()); snprintf(h[5], 160, "X-SB-Model: %.64s", dev[0] ? dev : "unknown"); snprintf(h[6], 160, "X-SB-OS: %.32s", osc[0] ? osc : "unknown"); /* (the relay takes [A-Za-z0-9 ._+-] there) */
  snprintf(h[7], 160, "X-SB-Arch: %s", ARCH); snprintf(h[8], 160, "X-SB-Form: %s", FORM);
  const char *hp[10] = { h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], h[8], NULL };
  const char *b = s2 ? s2 : body; int status = net_post_sync(stats_url(), hp, b, strlen(b), 15000);
  int gone = (status >= 200 && status < 300) || (status >= 400 && status < 500 && status != 429);
  fprintf(stderr, "[stats] today's device report: %d%s\n", status, status >= 200 && status < 300 ? " (taken)" : gone ? " (refused: let go)" : " (kept for later)");
  if (gone) { unlink(statsPath); __atomic_store_n(&perfSent, 1, __ATOMIC_RELEASE); } /* store_set("statsSent"/"statsExtra") runs on the main thread in stats_tick() */
  free(s2); free(body); __atomic_store_n(&statsBusy, 0, __ATOMIC_RELEASE); return NULL; }
static void stats_tick(void) {
  if (__atomic_exchange_n(&perfSent, 0, __ATOMIC_ACQ_REL)) {
    char day[16]; stats_today(day, sizeof day);
    if (!strcmp(store_get("statsSent", ""), day)) store_set("statsExtra", day); else store_set("statsSent", day);
    perf_reset();
  }
  double t = SDL_GetTicks() / 1000.0; static double lastTry = -1e9; static double W = -1; if (W < 0) W = getenv("SB_STATS_DELAY") ? atof(getenv("SB_STATS_DELAY")) : 300; /* (development: a shorter wait) */
  if (__atomic_load_n(&statsBusy, __ATOMIC_ACQUIRE) || t - lastTry < W || (statsAt > 0 && t - statsAt < W) || t - startTicks / 1000.0 < (W < 60 ? W : 60)) return; /* (5 minutes after a film closed, a minute after a start; tried again at most every 5 minutes) */
  if (!stats_url()[0] || !stats_on() || !notice_seen() || player_busy()) return; /* (nothing while a film plays) */
  stats_path(); struct stat st; if (!statsPath[0] || stat(statsPath, &st)) return;
  char day[16]; stats_today(day, sizeof day); if (!strcmp(store_get("statsSent", ""), day) && !strcmp(store_get("statsDay", ""), day) && strcmp(store_get("statsAlert", ""), day)) return; /* (today's went: an older day's waiting one goes the next day) */
  lastTry = t; __atomic_store_n(&statsBusy, 1, __ATOMIC_RELEASE); pthread_t th; if (pthread_create(&th, NULL, stats_job, NULL)) __atomic_store_n(&statsBusy, 0, __ATOMIC_RELEASE); else pthread_detach(th); }
void crashrep_tick(void) {
  if (!crashrep_available() || !dir[0] || SDL_GetTicks() - startTicks < 8000) return; /* (the app's own start first) */
  stats_tick();
  if (done) return;
  if (!pending()) { done = 1; return; }
  if (!strcmp(consent(), "true") && notice_seen()) send_now(); }
int  crashrep_asking(void) { return crashrep_available() && dir[0] && !done && pending() && !consent()[0]; }
void crashrep_answer(int choice) {
  if (choice > 0) { store_set("crashReports", "true"); fprintf(stderr, "[crashrep] reports: on\n"); send_now(); }
  else if (choice < 0) { store_set("crashReports", "false"); pthread_mutex_lock(&mu); meta_load(); drop("reports: off"); done = 1; pthread_mutex_unlock(&mu); }
  else { pthread_mutex_lock(&mu); meta_load(); drop("not this one"); done = 1; pthread_mutex_unlock(&mu); } }
