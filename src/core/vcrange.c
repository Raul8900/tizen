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
static void policy(VcReply *r, const char *v) {
  for (const char *p = skip(v); *p; ) {
    if (starts(p, "no-store")) r->noStore = 1;
    if (starts(p, "no-cache") || starts(p, "must-revalidate")) r->revalidate = 1;
    if (starts(p, "max-age")) {
      const char *t = skip(p + 7); long long age;
      if (*t == '=') t = skip(t + 1);
      else r->revalidate = 1;
      if (!number(&t, &age) || !age || !strchr(",\r\n", *skip(t))) r->revalidate = 1;
      else if (!r->maxAge || age < r->maxAge) r->maxAge = age;
    }
    p = strchr(p, ','); if (!p) break;
    p = skip(p + 1);
  }
}
void vc_header(const char *line, void *ud) {
  VcReply *r = ud;
  if (starts(line, "HTTP/")) {
    memset(r, 0, sizeof *r);
    if (sscanf(line, "HTTP/%*s %d", &r->code) != 1) r->bad = 1;
    return;
  }
  if (r->done || r->code != 206) return;
  if (*line == '\n' || *line == '\r') { r->done = 1; return; }
  const char *v = strchr(line, ':'); if (!v) return;
  v = skip(v + 1);
  size_t n = strcspn(v, "\r\n");
  while (n && (v[n - 1] == ' ' || v[n - 1] == '\t')) n--;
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
  else if (starts(line, "Age:") || starts(line, "Expires:")) r->revalidate = 1;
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
