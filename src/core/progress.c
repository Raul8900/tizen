#include "core/progress.h"
#include "core/profiles.h"
#include "core/store.h"
#include "core/stremio.h"
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PROG_MAX_ITEMS 4
#define PROG_MAX_BYTES 65536

typedef struct {
  char id[SB_ID], vid[SB_VID], type[16], name[256], iso[40];
  double to, dur;
  long long ts;
} ProgEntry;

static pthread_mutex_t progMu = PTHREAD_MUTEX_INITIALIZER;
static struct {
  char file[1200];
  ProgEntry items[PROG_MAX_ITEMS];
  int n;
} M;
static unsigned progGen;
static long long lastClockMs;

static void copy_s(char *dst, size_t cap, const char *s) {
  if (!cap) return;
  if (!s) { dst[0] = 0; return; }
  size_t n = strlen(s);
  if (n >= cap) n = cap - 1;
  memcpy(dst, s, n);
  dst[n] = 0;
}

static int days_in_month(int y, int m) {
  static const int D[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
  if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) return 29;
  return D[m - 1];
}

/* Portable UTC civil-to-epoch seconds (no timezone or timegm dependency). */
static int civil_utc_sec(int y, int m, int d, int hh, int mm, int ss, long long *out) {
  if (y < 1970 || y > 9999 || m < 1 || m > 12 || d < 1 || d > days_in_month(y, m) ||
      hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 60) return 0;
  if (ss == 60) ss = 59;
  long long yr = y - (m <= 2);
  long long era = (yr >= 0 ? yr : yr - 399) / 400;
  long long yoe = yr - era * 400;
  long long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  long long days = era * 146097 + doe - 719468;
  *out = days * 86400LL + hh * 3600LL + mm * 60LL + ss;
  return 1;
}

double progress_iso_ms(const char *s) {
  if (!s || strlen(s) < 19) return 0;
  int y = 0, mo = 0, d = 0, hh = 0, mm = 0, ss = 0;
  int consumed = 0;
  if (sscanf(s, "%d-%d-%dT%d:%d:%d%n", &y, &mo, &d, &hh, &mm, &ss, &consumed) != 6 || consumed < 19)
    return 0;
  long long sec = 0;
  if (!civil_utc_sec(y, mo, d, hh, mm, ss, &sec)) return 0;
  int ms = 0;
  const char *p = s + consumed;
  if (*p == '.') {
    p++;
    int mult = 100;
    while (*p >= '0' && *p <= '9') {
      if (mult > 0) { ms += (*p - '0') * mult; mult /= 10; }
      p++;
    }
  }
  return (double)sec * 1000.0 + ms;
}

static void format_iso(long long ms, char *out, size_t cap) {
  if (!out || !cap) return;
  if (ms < 0) ms = 0;
  time_t sec = (time_t)(ms / 1000);
  int rem = (int)(ms % 1000);
  struct tm tm;
  memset(&tm, 0, sizeof tm);
  gmtime_r(&sec, &tm);
  snprintf(out, cap, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
           tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
           tm.tm_hour, tm.tm_min, tm.tm_sec, rem);
}

long long progress_now_ms(char *isoOut, size_t isoCap) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  long long ms = (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
  pthread_mutex_lock(&progMu);
  if (ms <= lastClockMs) ms = lastClockMs + 1;
  lastClockMs = ms;
  pthread_mutex_unlock(&progMu);
  if (isoOut && isoCap) format_iso(ms, isoOut, isoCap);
  return ms;
}

void progress_path(char *out, size_t cap) {
  if (!out || !cap) return;
  out[0] = 0;
  const char *dir = store_data_dir();
  if (!dir || !*dir) return;
  char nm[200];
  profiles_person_file("progress.json", nm, sizeof nm);
  snprintf(out, cap, "%s/%s", dir, nm);
}

int progress_exists(const char *file) {
  return file && *file && access(file, F_OK) == 0;
}

void progress_reset_cache(void) {
  pthread_mutex_lock(&progMu);
  memset(&M, 0, sizeof M);
  pthread_mutex_unlock(&progMu);
}

void progress_remove_file(const char *file) {
  if (!file || !*file) return;
  pthread_mutex_lock(&progMu);
  if (!strcmp(M.file, file)) memset(&M, 0, sizeof M);
  pthread_mutex_unlock(&progMu);
  __atomic_add_fetch(&progGen, 1, __ATOMIC_ACQ_REL);
  store_remove_file(file);
}

static void mem_upsert_locked(const char *file, const ProgEntry *e) {
  if (strcmp(M.file, file)) {
    memset(&M, 0, sizeof M);
    copy_s(M.file, sizeof M.file, file);
  }
  for (int i = 0; i < M.n; i++) {
    if (!strcmp(M.items[i].id, e->id)) {
      if (e->ts >= M.items[i].ts) M.items[i] = *e;
      return;
    }
  }
  if (M.n < PROG_MAX_ITEMS) {
    M.items[M.n++] = *e;
    return;
  }
  int oldest = 0;
  for (int i = 1; i < M.n; i++)
    if (M.items[i].ts < M.items[oldest].ts) oldest = i;
  M.items[oldest] = *e;
}

static char *serialize_locked(void) {
  cJSON *root = cJSON_CreateObject();
  if (!root) return NULL;
  cJSON_AddNumberToObject(root, "v", 1);
  cJSON *items = cJSON_AddObjectToObject(root, "items");
  for (int i = 0; i < M.n; i++) {
    const ProgEntry *e = &M.items[i];
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "vid", e->vid);
    cJSON_AddStringToObject(o, "type", e->type[0] ? e->type : "movie");
    cJSON_AddStringToObject(o, "name", e->name);
    cJSON_AddNumberToObject(o, "to", e->to);
    cJSON_AddNumberToObject(o, "dur", e->dur);
    cJSON_AddNumberToObject(o, "ts", (double)e->ts);
    cJSON_AddStringToObject(o, "iso", e->iso);
    cJSON_AddItemToObject(items, e->id, o);
  }
  char *s = cJSON_PrintUnformatted(root);
  cJSON_Delete(root);
  return s;
}

int progress_save_file(const char *file, const char *id, const char *vid, const char *type,
                       const char *name, double timeOffsetMs, double durationMs,
                       long long tsMs, const char *iso, int sync) {
  if (!file || !*file || !id || !*id) return 0;
  if (!isfinite(timeOffsetMs) || timeOffsetMs < 0 || !isfinite(durationMs) || durationMs < 0) return 0;
  ProgEntry e;
  memset(&e, 0, sizeof e);
  copy_s(e.id, sizeof e.id, id);
  copy_s(e.vid, sizeof e.vid, vid ? vid : "");
  copy_s(e.type, sizeof e.type, type && *type ? type : "movie");
  copy_s(e.name, sizeof e.name, name ? name : "");
  e.to = timeOffsetMs;
  e.dur = durationMs;
  if (tsMs > 0) {
    e.ts = tsMs;
    if (iso && *iso) copy_s(e.iso, sizeof e.iso, iso);
    else format_iso(tsMs, e.iso, sizeof e.iso);
  } else {
    e.ts = progress_now_ms(e.iso, sizeof e.iso);
  }
  pthread_mutex_lock(&progMu);
  mem_upsert_locked(file, &e);
  char *json = serialize_locked();
  pthread_mutex_unlock(&progMu);
  if (!json) return 0;
  size_t len = strlen(json);
  int ok = 1;
  if (sync) ok = store_write_latest_now(file, json, len, &progGen);
  else store_write_latest_async(file, json, len, &progGen);
  free(json);
  return ok;
}

static double json_ts_ms(const cJSON *v) {
  if (cJSON_IsNumber(v) && isfinite(v->valuedouble) && v->valuedouble > 0) return v->valuedouble;
  if (cJSON_IsString(v) && v->valuestring) return progress_iso_ms(v->valuestring);
  return 0;
}

static double lib_item_ts_ms(const cJSON *l) {
  if (!cJSON_IsObject(l)) return 0;
  double mt = json_ts_ms(cJSON_GetObjectItemCaseSensitive(l, "_mtime"));
  const cJSON *s = cJSON_GetObjectItemCaseSensitive(l, "state");
  double lw = cJSON_IsObject(s) ? json_ts_ms(cJSON_GetObjectItemCaseSensitive(s, "lastWatched")) : 0;
  return lw > mt ? lw : mt;
}

static void replace_str(cJSON *o, const char *k, const char *v) {
  cJSON *n = cJSON_CreateString(v ? v : "");
  if (!n) return;
  cJSON_DeleteItemFromObjectCaseSensitive(o, k);
  cJSON_AddItemToObject(o, k, n);
}

static void replace_num(cJSON *o, const char *k, double v) {
  cJSON_DeleteItemFromObjectCaseSensitive(o, k);
  cJSON_AddNumberToObject(o, k, v);
}

static cJSON *make_min_item(const ProgEntry *e) {
  cJSON *o = cJSON_CreateObject();
  if (!o) return NULL;
  cJSON_AddStringToObject(o, "_id", e->id);
  cJSON_AddStringToObject(o, "name", e->name);
  cJSON_AddStringToObject(o, "type", e->type[0] ? e->type : "movie");
  char poster[96] = "", bg[96] = "", logo[96] = "";
  if (e->id[0] == 't' && e->id[1] == 't' && e->id[2]) {
    snprintf(poster, sizeof poster, "https://images.metahub.space/poster/medium/%s/img", e->id);
    snprintf(bg, sizeof bg, "https://images.metahub.space/background/medium/%s/img", e->id);
    snprintf(logo, sizeof logo, "https://images.metahub.space/logo/medium/%s/img", e->id);
  }
  cJSON_AddStringToObject(o, "poster", poster);
  cJSON_AddStringToObject(o, "posterShape", "poster");
  cJSON_AddStringToObject(o, "background", bg);
  cJSON_AddStringToObject(o, "logo", logo);
  cJSON_AddStringToObject(o, "year", "");
  cJSON_AddBoolToObject(o, "removed", 1);
  cJSON_AddBoolToObject(o, "temp", 1);
  cJSON_AddStringToObject(o, "_ctime", e->iso);
  cJSON_AddStringToObject(o, "_mtime", e->iso);
  cJSON *s = cJSON_CreateObject();
  cJSON_AddStringToObject(s, "lastWatched", e->iso);
  cJSON_AddNumberToObject(s, "timeWatched", 0);
  cJSON_AddNumberToObject(s, "timeOffset", e->to);
  cJSON_AddNumberToObject(s, "overallTimeWatched", 0);
  cJSON_AddNumberToObject(s, "timesWatched", 0);
  cJSON_AddNumberToObject(s, "flaggedWatched", 0);
  cJSON_AddNumberToObject(s, "duration", e->dur);
  cJSON_AddStringToObject(s, "video_id", e->vid);
  cJSON_AddStringToObject(s, "watched", "");
  cJSON_AddBoolToObject(s, "noNotif", 0);
  cJSON_AddItemToObject(o, "state", s);
  return o;
}

int progress_reconcile_file(const char *file, cJSON *lib) {
  if (!file || !*file || !cJSON_IsObject(lib)) return 0;
  FILE *f = fopen(file, "rb");
  if (!f) return 0;
  if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
  long sz = ftell(f);
  if (sz <= 0 || sz > PROG_MAX_BYTES || fseek(f, 0, SEEK_SET) != 0) {
    fclose(f);
    fprintf(stderr, "[progress] ignored unreadable progress file\n");
    return 0;
  }
  char *buf = malloc((size_t)sz + 1);
  if (!buf) { fclose(f); return 0; }
  size_t got = fread(buf, 1, (size_t)sz, f);
  fclose(f);
  if (got != (size_t)sz || memchr(buf, 0, got) != NULL) {
    free(buf);
    fprintf(stderr, "[progress] ignored unreadable progress file\n");
    return 0;
  }
  buf[got] = 0;
  cJSON *root = cJSON_Parse(buf);
  free(buf);
  const cJSON *ver = cJSON_IsObject(root) ? cJSON_GetObjectItemCaseSensitive(root, "v") : NULL;
  const cJSON *items = cJSON_IsObject(root) ? cJSON_GetObjectItemCaseSensitive(root, "items") : NULL;
  if (!cJSON_IsNumber(ver) || ver->valuedouble != 1.0 || !cJSON_IsObject(items)) {
    cJSON_Delete(root);
    fprintf(stderr, "[progress] ignored unreadable progress file\n");
    return 0;
  }

  ProgEntry parsed[PROG_MAX_ITEMS];
  int np = 0, applied = 0, seen = 0;
  const cJSON *it = NULL;
  cJSON_ArrayForEach(it, items) {
    if (++seen > 16) break;
    if (!it->string || !it->string[0] || strlen(it->string) >= SB_ID || !cJSON_IsObject(it)) continue;
    const cJSON *jvid = cJSON_GetObjectItemCaseSensitive(it, "vid");
    const cJSON *jto = cJSON_GetObjectItemCaseSensitive(it, "to");
    const cJSON *jdur = cJSON_GetObjectItemCaseSensitive(it, "dur");
    const cJSON *jts = cJSON_GetObjectItemCaseSensitive(it, "ts");
    const cJSON *jiso = cJSON_GetObjectItemCaseSensitive(it, "iso");
    const cJSON *jtype = cJSON_GetObjectItemCaseSensitive(it, "type");
    const cJSON *jname = cJSON_GetObjectItemCaseSensitive(it, "name");
    if (!cJSON_IsString(jvid) || !jvid->valuestring || strlen(jvid->valuestring) >= SB_VID) continue;
    if (!cJSON_IsNumber(jto) || !isfinite(jto->valuedouble) || jto->valuedouble < 0 || jto->valuedouble > 1e12) continue;
    if (!cJSON_IsNumber(jdur) || !isfinite(jdur->valuedouble) || jdur->valuedouble < 0 || jdur->valuedouble > 1e12) continue;
    if (!cJSON_IsNumber(jts) || !isfinite(jts->valuedouble) || jts->valuedouble <= 0) continue;
    if (!cJSON_IsString(jiso) || !jiso->valuestring || progress_iso_ms(jiso->valuestring) <= 0) continue;

    ProgEntry e;
    memset(&e, 0, sizeof e);
    copy_s(e.id, sizeof e.id, it->string);
    copy_s(e.vid, sizeof e.vid, jvid->valuestring);
    copy_s(e.type, sizeof e.type, cJSON_IsString(jtype) && jtype->valuestring && *jtype->valuestring ? jtype->valuestring : "movie");
    copy_s(e.name, sizeof e.name, cJSON_IsString(jname) && jname->valuestring ? jname->valuestring : "");
    copy_s(e.iso, sizeof e.iso, jiso->valuestring);
    e.to = jto->valuedouble;
    e.dur = jdur->valuedouble;
    e.ts = (long long)llround(jts->valuedouble);
    if (np < PROG_MAX_ITEMS) parsed[np++] = e;

    cJSON *l = cJSON_GetObjectItemCaseSensitive(lib, e.id);
    if (l && cJSON_IsObject(l)) {
      double stTs = lib_item_ts_ms(l);
      if ((double)e.ts <= stTs) continue; /* state.json is newer or equal: keep state.json */
      cJSON *s = cJSON_GetObjectItemCaseSensitive(l, "state");
      if (!cJSON_IsObject(s)) {
        cJSON_DeleteItemFromObjectCaseSensitive(l, "state");
        s = cJSON_CreateObject();
        cJSON_AddItemToObject(l, "state", s);
      }
      const cJSON *rm = cJSON_GetObjectItemCaseSensitive(l, "removed");
      const cJSON *tp = cJSON_GetObjectItemCaseSensitive(l, "temp");
      if (cJSON_IsTrue(rm) && !cJSON_IsTrue(tp) && e.to > 0) {
        cJSON_DeleteItemFromObjectCaseSensitive(l, "temp");
        cJSON_AddBoolToObject(l, "temp", 1);
      }
      replace_num(s, "timeOffset", e.to);
      replace_num(s, "duration", e.dur);
      replace_str(s, "video_id", e.vid);
      replace_str(s, "lastWatched", e.iso);
      replace_str(l, "_mtime", e.iso);
      applied++;
    } else {
      cJSON *ni = make_min_item(&e);
      if (ni) {
        cJSON_DeleteItemFromObjectCaseSensitive(lib, e.id);
        cJSON_AddItemToObject(lib, e.id, ni);
        applied++;
      }
    }
  }
  cJSON_Delete(root);

  pthread_mutex_lock(&progMu);
  memset(&M, 0, sizeof M);
  copy_s(M.file, sizeof M.file, file);
  for (int i = 0; i < np; i++) M.items[M.n++] = parsed[i];
  pthread_mutex_unlock(&progMu);
  return applied;
}
