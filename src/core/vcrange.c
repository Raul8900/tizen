#include "core/vcrange.h"
#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static int starts(const char *s, const char *prefix) {
  return !strncasecmp(s, prefix, strlen(prefix));
}
static const char *skip(const char *s) {
  while (*s == ' ' || *s == '\t') s++;
  return s;
}
static int number(const char **s, long long *result) {
  const char *p = *s;
  if (*p < '0' || *p > '9') return 0;
  long long x = 0;
  while (*p >= '0' && *p <= '9') {
    int d = *p++ - '0';
    if (x > (LLONG_MAX - d) / 10) return 0;
    x = x * 10 + d;
  }
  *s = p; *result = x;
  return 1;
}
static int host(const char *url, char out[256]) {
  if (!url || (!starts(url, "http://") && !starts(url, "https://"))) return 0;
  const char *p = strstr(url, "://") + 3;
  size_t n = strcspn(p, ":/?#");
  if (!n || n >= 256 || p[0] == '[' || memchr(p, '@', strcspn(p, "/?#"))) return 0;
  while (n && p[n - 1] == '.') n--;
  if (!n) return 0;
  memcpy(out, p, n); out[n] = 0;
  return 1;
}
static int domain(const char *hostName, const char *suffix) {
  size_t n = strlen(hostName), m = strlen(suffix);
  return n >= m && (m == n || hostName[n - m - 1] == '.') && !strcasecmp(hostName + n - m, suffix);
}
int vc_torbox(const char *url) {
  /* TorBox downloads can resolve directly to a regional Hyperdrive host. */
  static const char *const domains[] = {"torbox.app", "tb-cdn.cx", "tb-cdn.io",
    "tb-cdn.pw", "tb-cdn.sh", "tb-cdn.st", "tb-cdn.to", "tb-cdn.earth"};
  char h[256];
  if (!host(url, h)) return 0;
  for (size_t i = 0; i < sizeof domains / sizeof domains[0]; i++)
    if (domain(h, domains[i])) return 1;
  return 0;
}
int vc_torbox_cdn(const char *url) {
  char h[256];
  if (!host(url, h)) return 0;
  return vc_torbox(url) && !domain(h, "torbox.app");
}
int vc_parse_location(const char *curUrl, const char *headerLine, char *out, size_t cap) {
  if (!out || cap < 2) return 0;
  out[0] = 0;
  if (!headerLine || !starts(headerLine, "Location:")) return 0;
  const char *v = skip(headerLine + 9);
  size_t n = strcspn(v, "\r\n");
  while (n && (v[n - 1] == ' ' || v[n - 1] == '\t')) n--;
  if (!n || n >= cap) return 0;
  char loc[4096];
  if (n >= sizeof loc) return 0;
  memcpy(loc, v, n); loc[n] = 0;
  if (strpbrk(loc, "\r\n\t ")) return 0;
  if (starts(loc, "http://") || starts(loc, "https://")) {
    memcpy(out, loc, n + 1);
    return 1;
  }
  if (!curUrl || (!starts(curUrl, "http://") && !starts(curUrl, "https://"))) return 0;
  const char *schemeEnd = strstr(curUrl, "://");
  if (!schemeEnd) return 0;
  if (loc[0] == '/' && loc[1] == '/') {
    size_t schLen = (size_t)(schemeEnd + 1 - curUrl); /* includes ':' */
    if (schLen + n + 1 > cap) return 0;
    memcpy(out, curUrl, schLen);
    memcpy(out + schLen, loc, n + 1);
    return 1;
  }
  const char *end = curUrl + strcspn(curUrl, "?#");
  const char *pathStart = strchr(schemeEnd + 3, '/');
  size_t baseLen = 0;
  int needSlash = 0;
  if (loc[0] == '/') {
    size_t qh = strcspn(schemeEnd + 3, "/?#");
    baseLen = (size_t)(schemeEnd + 3 + qh - curUrl);
  } else if (pathStart && pathStart < end) {
    const char *sl = end;
    while (sl > pathStart && sl[-1] != '/') sl--;
    baseLen = (size_t)(sl - curUrl);
  } else {
    baseLen = (size_t)(end - curUrl);
    needSlash = 1;
  }
  if (baseLen + (size_t)needSlash + n + 1 > cap) return 0;
  memcpy(out, curUrl, baseLen);
  if (needSlash) out[baseLen++] = '/';
  memcpy(out + baseLen, loc, n + 1);
  return 1;
}
int vc_suffix_range_ok(const VcReply *r, long long wantLen) {
  if (!r || wantLen <= 0 || r->bad || r->code != 206 || !r->ranged || r->total <= 0) return 0;
  if (r->end != r->total || r->noStore) return 0;
  long long expect = wantLen < r->total ? wantLen : r->total;
  if (r->start != r->total - expect) return 0;
  if (r->hasLength && r->length != expect) return 0;
  return 1;
}
long long vc_trim_end_for_span(long long pos, long long end, long long spanStart, long long spanEnd) {
  if (spanEnd <= spanStart || spanStart <= pos || spanStart >= end) return end;
  return spanStart;
}
int vc_eligible(const char *url, const char *headers) {
  char h[256];
  if (!host(url, h) || domain(h, "localhost") || starts(h, "127.") || !strcmp(h, "0.0.0.0") ||
      strpbrk(url, "\r\n\t ") || strcasestr(url, ".m3u8") || strcasestr(url, ".mpd") ||
      strcasestr(url, ".ism/manifest")) return 0;
  /* Requests with credentials, custom ranges or response overrides stay
     with the existing header proxy, including its redirect handling. */
  for (const char *p = headers; p && *p; ) {
    if (!starts(p, "User-Agent:") && !starts(p, "Referer:") && !starts(p, "Origin:") &&
        !starts(p, "Accept:") && !starts(p, "Accept-Language:")) return 0;
    p += strcspn(p, "\r\n");
    if (*p == '\r') return 0;
    if (*p) p++;
  }
  return 1;
}
int vc_format(const char *name) {
  if (!name) return VC_BINARY;
  size_t n = strcspn(name, "?#");
  if (n >= 4 && !strncasecmp(name + n - 4, ".mkv", 4)) return VC_MKV;
  if (n >= 4 && (!strncasecmp(name + n - 4, ".mp4", 4) || !strncasecmp(name + n - 4, ".m4v", 4))) return VC_MP4;
  if (n >= 5 && !strncasecmp(name + n - 5, ".webm", 5)) return VC_WEBM;
  if (n >= 4 && !strncasecmp(name + n - 4, ".avi", 4)) return VC_AVI;
  return VC_BINARY;
}
const char *vc_type(int format) {
  switch (format) {
    case VC_MKV: return "video/x-matroska";
    case VC_MP4: return "video/mp4";
    case VC_WEBM: return "video/webm";
    case VC_AVI: return "video/x-msvideo";
    default: return "application/octet-stream";
  }
}
static int is_delim(char c) {
  return !c || c == ',' || c == ' ' || c == '\t' || c == '\r' || c == '\n';
}
static int tok_bare(const char *p, const char *kw) {
  size_t m = strlen(kw);
  return !strncasecmp(p, kw, m) && is_delim(p[m]);
}
static int tok_opt_eq(const char *p, const char *kw) {
  size_t m = strlen(kw);
  return !strncasecmp(p, kw, m) && (is_delim(p[m]) || p[m] == '=');
}
static const char *next_directive(const char *p) {
  int inQuote = 0;
  while (*p && *p != '\r' && *p != '\n') {
    if (inQuote) {
      if (*p == '\\' && p[1] && p[1] != '\r' && p[1] != '\n') p += 2;
      else { if (*p == '"') inQuote = 0; p++; }
    } else if (*p == '"') {
      inQuote = 1; p++;
    } else if (*p == ',') {
      return skip(p + 1);
    } else {
      p++;
    }
  }
  return NULL;
}
static int parse_month(const char *s) {
  static const char *const M[12] = {
    "Jan", "Feb", "Mar", "Apr", "May", "Jun",
    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
  };
  for (int i = 0; i < 12; i++)
    if (!strncasecmp(s, M[i], 3)) return i + 1;
  return 0;
}
static int days_in_month(int y, int m) {
  static const int D[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) return 29;
  return D[m - 1];
}
/* Howard Hinnant's exact civil-to-days formula (UTC epoch seconds, no locale/TZ). */
static int civil_epoch(int y, int m, int d, int hh, int mm, int ss, long long *out) {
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
/* Parse RFC 9110 §5.6.7 HTTP-date (IMF-fixdate, RFC 850, or asctime). */
static int parse_http_date(const char *v, size_t n, long long *out) {
  if (!v || n < 20 || n >= 64) return 0;
  char b[64]; memcpy(b, v, n); b[n] = 0;
  char mon[8] = "", tz[8] = "";
  int d = 0, y = 0, hh = 0, mm = 0, ss = 0;
  const char *comma = strchr(b, ',');
  if (comma) {
    const char *p = skip(comma + 1);
    char extra = 0;
    if (sscanf(p, "%d %3[A-Za-z] %d %d:%d:%d %3s %c", &d, mon, &y, &hh, &mm, &ss, tz, &extra) == 7 &&
        !strcasecmp(tz, "GMT")) {
      int m = parse_month(mon);
      return m && civil_epoch(y, m, d, hh, mm, ss, out);
    }
    if (sscanf(p, "%d-%3[A-Za-z]-%d %d:%d:%d %3s %c", &d, mon, &y, &hh, &mm, &ss, tz, &extra) == 7 &&
        !strcasecmp(tz, "GMT")) {
      if (y >= 0 && y < 100) y += y < 70 ? 2000 : 1900;
      int m = parse_month(mon);
      return m && civil_epoch(y, m, d, hh, mm, ss, out);
    }
    return 0;
  }
  char wk[8] = "", extra = 0;
  if (sscanf(b, "%3[A-Za-z] %3[A-Za-z] %d %d:%d:%d %d %c", wk, mon, &d, &hh, &mm, &ss, &y, &extra) == 7) {
    int m = parse_month(mon);
    return m && civil_epoch(y, m, d, hh, mm, ss, out);
  }
  return 0;
}
static void policy(VcReply *r, const char *v) {
  for (const char *p = skip(v); p && *p && *p != '\r' && *p != '\n'; p = next_directive(p)) {
    if (tok_bare(p, "no-store")) r->noStore = 1;
    else if (tok_opt_eq(p, "no-cache")) r->revalidate = 1;
    else if (tok_bare(p, "must-revalidate")) r->mustRevalidate = 1;
    else if (tok_opt_eq(p, "max-age")) {
      const char *t = skip(p + 7); long long age = 0;
      int ok = 0;
      if (*t == '=') {
        t = skip(t + 1);
        int quoted = *t == '"';
        if (quoted) t++;
        ok = number(&t, &age);
        if (ok && quoted) { ok = *t == '"'; if (ok) t++; }
        if (ok) ok = is_delim(*skip(t));
      }
      if (!ok || !age) r->revalidate = 1;
      else {
        if (!r->hasMaxAge || age < r->maxAge) r->maxAge = age;
        r->hasMaxAge = 1;
      }
    }
  }
}
void vc_header(const char *line, void *ud) {
  VcReply *r = ud;
  if (starts(line, "HTTP/")) {
    memset(r, 0, sizeof *r);
    if (sscanf(line, "HTTP/%*s %d", &r->code) != 1) r->bad = 1;
    return;
  }
  if (r->done) return;
  if (*line == '\n' || *line == '\r') { r->done = 1; return; }
  if (r->code != 206 && r->code != 429 && r->code < 500) return;
  const char *v = strchr(line, ':'); if (!v) return;
  v = skip(v + 1);
  size_t n = strcspn(v, "\r\n");
  while (n && (v[n - 1] == ' ' || v[n - 1] == '\t')) n--;
  if (r->code != 206) {
    if (starts(line, "Date:")) {
      long long ds = 0;
      if (parse_http_date(v, n, &ds)) { r->hasDate = 1; r->dateSec = ds; }
    } else if (starts(line, "Retry-After:")) {
      const char *t = v; long long sec = 0, dt = 0;
      if (number(&t, &sec) && (size_t)(t - v) == n) {
        r->hasRetryAfter = 1; r->hasRetryDate = 0; r->retryAfterSec = sec;
      } else if (parse_http_date(v, n, &dt)) {
        r->hasRetryDate = 1; r->hasRetryAfter = 0; r->retryDateSec = dt;
      }
    }
    return;
  }
  if (starts(line, "Content-Range:")) {
    if (r->ranged || !starts(v, "bytes ")) { r->bad = 1; return; }
    v = skip(v + 6); long long last;
    if (!number(&v, &r->start) || *v++ != '-' || !number(&v, &last) ||
        *v++ != '/' || !number(&v, &r->total) || !strchr("\r\n", *skip(v)) ||
        r->total > (1LL << 54) || last < r->start || last >= r->total) { r->bad = 1; return; }
    r->end = last + 1; r->ranged = 1;
  } else if (starts(line, "Content-Length:")) {
    if (r->hasLength || !number(&v, &r->length) || !strchr("\r\n", *skip(v))) r->bad = 1;
    r->hasLength = 1;
  } else if (starts(line, "Content-Encoding:")) {
    if (n != 8 || !starts(v, "identity")) r->bad = 1;
  } else if (starts(line, "Content-Type:")) {
    if (starts(v, "video/x-matroska")) r->format = VC_MKV;
    else if (starts(v, "video/mp4")) r->format = VC_MP4;
    else if (starts(v, "video/webm")) r->format = VC_WEBM;
    else if (starts(v, "video/x-msvideo")) r->format = VC_AVI;
    else if (starts(v, "text/") || starts(v, "multipart/") || strcasestr(v, "mpegurl") ||
             strcasestr(v, "dash+xml") || strcasestr(v, "json") || strcasestr(v, "html")) r->bad = 1;
  } else if (starts(line, "ETag:")) {
    if (n >= 2 && n < sizeof r->etag && *v == '"' && v[n - 1] == '"') {
      if (r->etag[0]) r->bad = 1;
      for (size_t i = 1; i + 1 < n; i++)
        if ((unsigned char)v[i] < 0x21 || v[i] == '"' || v[i] == 0x7f) r->bad = 1;
      memcpy(r->etag, v, n); r->etag[n] = 0;
    }
  } else if (starts(line, "Last-Modified:")) {
    if (n >= sizeof r->modified || r->modified[0]) { r->bad = 1; return; }
    memcpy(r->modified, v, n); r->modified[n] = 0;
  } else if (starts(line, "Cache-Control:") || starts(line, "Pragma:")) policy(r, v);
  else if (starts(line, "Vary:") && *v == '*') r->noStore = 1;
  else if (starts(line, "Age:")) {
    const char *t = v; long long age = 0;
    if (!number(&t, &age) || (size_t)(t - v) != n) r->revalidate = 1;
    else { if (!r->hasAge || age > r->ageVal) r->ageVal = age; r->hasAge = 1; }
  } else if (starts(line, "Date:")) {
    long long ds = 0;
    if (parse_http_date(v, n, &ds)) { r->hasDate = 1; r->dateSec = ds; }
  } else if (starts(line, "Expires:")) {
    long long es = 0;
    if (parse_http_date(v, n, &es)) {
      if (!r->hasExpires || es < r->expiresSec) r->expiresSec = es;
    } else r->badExpires = 1;
    r->hasExpires = 1;
  }
}
long long vc_fresh_seconds(const VcReply *r, int provider, long long now, int *revalidate) {
  if (revalidate) *revalidate = 0;
  if (!r || r->noStore || r->revalidate) {
    if (revalidate) *revalidate = 1;
    return 0;
  }
  long long life = 0;
  if (r->hasMaxAge) {
    life = r->maxAge;
  } else if (r->hasExpires) {
    if (r->badExpires) {
      if (revalidate) *revalidate = 1;
      return 0;
    }
    long long base = r->hasDate ? r->dateSec : now;
    life = r->expiresSec - base;
    if (life <= 0) {
      if (revalidate) *revalidate = 1;
      return 0;
    }
  } else if (r->mustRevalidate) {
    if (revalidate) *revalidate = 1;
    return 0;
  } else if (provider) {
    life = VC_TORBOX_FRESH_MAX;
  } else {
    return 0;
  }
  if (r->hasAge) {
    if (r->ageVal >= life) {
      if (revalidate) *revalidate = 1;
      return 0;
    }
    life -= r->ageVal;
  }
  long long cap = provider ? VC_TORBOX_FRESH_MAX : VC_OTHER_FRESH_MAX;
  if (life > cap) life = cap;
  return life;
}
int vc_retry_after(const VcReply *r, long long now, int defSec, int maxSec) {
  if (defSec < 1) defSec = 1;
  if (maxSec < defSec) maxSec = defSec;
  if (!r || (!r->hasRetryAfter && !r->hasRetryDate)) return defSec;
  long long sec = r->hasRetryAfter ? r->retryAfterSec
                                   : r->retryDateSec - (r->hasDate ? r->dateSec : now);
  if (sec < 1) return 1;
  if (sec > maxSec) return maxSec;
  return (int)sec;
}
int vc_reply_ok(const VcReply *r, long long from, long long end) {
  return r->done && !r->bad && !r->noStore && r->code == 206 && r->ranged &&
         r->start == from && r->end == (end < r->total ? end : r->total) &&
         (!r->hasLength || r->length == r->end - r->start);
}
int vc_range(const char *range, long long size, long long *from, long long *end) {
  *from = 0; *end = size;
  if (size <= 0) return 0;
  if (!range) return 1;
  const char *p = skip(range);
  if (!starts(p, "bytes=")) return 0;
  p += 6;
  if (*p == '-') {
    p++; long long suffix;
    if (!number(&p, &suffix) || !suffix) return 0;
    *from = suffix < size ? size - suffix : 0;
  } else {
    if (!number(&p, from) || *from >= size || *p++ != '-') return 0;
    if (*p && *p != '\r' && *p != '\n' && *p != ' ' && *p != '\t') {
      long long last;
      if (!number(&p, &last) || last < *from) return 0;
      if (last < size) *end = last + 1;
    }
  }
  return !*skip(p) || *skip(p) == '\r' || *skip(p) == '\n';
}
int vc_renew_stream_ok(const char *origFilename, const char *origUrl,
                       const char *newFilename, const char *newUrl,
                       const char *newHdrs, const char *newRhdrs, int newP2p) {
  if (!origFilename || !*origFilename || !origUrl || !*origUrl) return 0;
  if (!newFilename || !*newFilename || !newUrl || !*newUrl) return 0;
  if (newP2p || (newRhdrs && *newRhdrs)) return 0;
  if (strcmp(origFilename, newFilename) != 0) return 0;
  if (strcmp(origUrl, newUrl) == 0) return 0;
  return vc_eligible(newUrl, newHdrs);
}
