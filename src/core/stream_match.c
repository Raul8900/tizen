#include "core/stream_match.h"
#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static int ci_contains(const char *hay, const char *needle) {
  if (!hay || !needle || !needle[0]) return 0;
  size_t nl = strlen(needle);
  for (const char *p = hay; *p; p++) {
    size_t i = 0;
    while (i < nl && p[i] &&
           tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
      i++;
    if (i == nl) return 1;
  }
  return 0;
}

static int ci_word(const char *hay, const char *word) {
  if (!hay || !word || !word[0]) return 0;
  size_t wl = strlen(word);
  for (const char *p = hay; *p; p++) {
    size_t i = 0;
    while (i < wl && p[i] &&
           tolower((unsigned char)p[i]) == tolower((unsigned char)word[i]))
      i++;
    if (i != wl) continue;
    int leftOk = (p == hay) || !isalnum((unsigned char)p[-1]);
    int rightOk = !isalnum((unsigned char)p[wl]);
    if (leftOk && rightOk) return 1;
  }
  return 0;
}

static int parse_label_size(const char *t, double *siOut, double *binOut) {
  if (!t || !*t) return 0;
  for (const char *p = t; *p; p++) {
    unsigned char ch = (unsigned char)*p;
    if (!isdigit(ch)) continue;
    /* Skip digits attached to letters/words/dots like "x265", "1080p", "DDP5.1 TB", "H264". */
    if (p > t && (isalnum((unsigned char)p[-1]) || p[-1] == '.')) continue;
    const char *q = p;
    while (isdigit((unsigned char)*q)) q++;
    if ((*q == '.' || *q == ',') && isdigit((unsigned char)q[1])) {
      q++;
      while (isdigit((unsigned char)*q)) q++;
    }
    const char *e = q;
    while (*e == ' ') e++;
    char u[4] = {0};
    for (int i = 0; i < 3 && e[i]; i++) u[i] = (char)tolower((unsigned char)e[i]);
    int ul = 0, isTb = 0;
    double siMult = 0, binMult = 0;
    if (!strncmp(u, "tib", 3)) { ul = 3; siMult = binMult = 1099511627776.0; isTb = 1; }
    else if (!strncmp(u, "gib", 3)) { ul = 3; siMult = binMult = 1073741824.0; }
    else if (!strncmp(u, "mib", 3)) { ul = 3; siMult = binMult = 1048576.0; }
    else if (!strncmp(u, "kib", 3)) { ul = 3; siMult = binMult = 1024.0; }
    else if (!strncmp(u, "tb", 2)) { ul = 2; siMult = 1e12; binMult = 1099511627776.0; isTb = 1; }
    else if (!strncmp(u, "gb", 2)) { ul = 2; siMult = 1e9; binMult = 1073741824.0; }
    else if (!strncmp(u, "mb", 2)) { ul = 2; siMult = 1e6; binMult = 1048576.0; }
    else if (!strncmp(u, "kb", 2)) { ul = 2; siMult = 1e3; binMult = 1024.0; }
    if (!ul || isalnum((unsigned char)e[ul]) || (isTb && e[ul] == '+')) continue;
    char num[48];
    size_t n = (size_t)(q - p);
    if (n >= sizeof num) n = sizeof num - 1;
    memcpy(num, p, n);
    num[n] = 0;
    for (size_t i = 0; i < n; i++) if (num[i] == ',') num[i] = '.';
    double v = strtod(num, NULL);
    if (isTb && v > 500.0) continue; /* reject years like "2024 TB" */
    if (v > 0) {
      if (siOut) *siOut = v * siMult;
      if (binOut) *binOut = v * binMult;
      return 1;
    }
  }
  return 0;
}

double stream_match_label_bytes(const char *t) {
  double si = 0;
  return parse_label_size(t, &si, NULL) ? si : 0;
}

static int stream_size_pair(const Stream *s, double *siOut, double *binOut) {
  if (!s) return 0;
  if (s->size > 0) { *siOut = *binOut = s->size; return 1; }
  if (parse_label_size(s->title, siOut, binOut)) return 1;
  return parse_label_size(s->name, siOut, binOut);
}

double stream_match_size_bytes(const Stream *s) {
  double si = 0, bin = 0;
  return stream_size_pair(s, &si, &bin) ? si : 0;
}

static int has_ci_tok(const char *hay, const char *tok) {
  if (!hay || !tok || !tok[0]) return 0;
  size_t tl = strlen(tok);
  for (const char *p = hay; *p; p++) {
    size_t i = 0;
    while (i < tl && p[i] &&
           tolower((unsigned char)p[i]) == tolower((unsigned char)tok[i]))
      i++;
    if (i != tl) continue;
    int leftOk = (p == hay) || (!isalnum((unsigned char)p[-1]) && p[-1] != '-');
    if (leftOk) return 1;
  }
  return 0;
}

static int has_uncached_marker(const char *s) {
  if (!s || !*s) return 0;
  if (ci_contains(s, "download]") || ci_contains(s, "uncached") ||
      ci_contains(s, "needs to download") || strstr(s, "\xe2\x8f\xb3") != NULL ||
      strstr(s, "\xe2\xac\x87") != NULL || strstr(s, "\xe2\x9d\x8c") != NULL ||
      strstr(s, "\xe2\x98\x81") != NULL)
    return 1;
  /* Bare "[TB]" without "+" or lightning bolt marks an uncached TorBox entry
     in StremThru Torz / AIOStreams. */
  if (ci_contains(s, "[tb]") && !ci_contains(s, "[tb+]") && !strstr(s, "\xe2\x9a\xa1"))
    return 1;
  return 0;
}

static int has_other_debrid(const char *addon, const char *name, const char *title) {
  static const char *const NAMES[] = {
    "real-debrid", "realdebrid", "alldebrid", "all-debrid",
    "premiumize", "debrid-link", "debridlink", "easydebrid", "offcloud", "put.io", "putio"
  };
  static const char *const BRACKETS[] = { "[rd", "[ad", "[pm", "[dl", "[ed", "[oc" };
  static const char *const PLUS[] = { "rd+", "ad+", "pm+", "dl+", "ed+", "oc+" };
  const char *fields[3] = { addon, name, title };
  for (int f = 0; f < 3; f++) {
    const char *s = fields[f];
    if (!s || !*s) continue;
    for (size_t i = 0; i < sizeof NAMES / sizeof NAMES[0]; i++)
      if (ci_contains(s, NAMES[i])) return 1;
    for (size_t i = 0; i < sizeof PLUS / sizeof PLUS[0]; i++)
      if (has_ci_tok(s, PLUS[i])) return 1;
    /* Restrict bare 2-letter bracket tags to addon/name to avoid rejecting
       release tags like [DL], [AD], or [ED] in title text. */
    if (f < 2) {
      for (size_t i = 0; i < sizeof BRACKETS / sizeof BRACKETS[0]; i++)
        if (ci_contains(s, BRACKETS[i])) return 1;
    }
  }
  return 0;
}

static int has_torbox_signal(const Stream *s) {
  if (ci_contains(s->addon, "torbox") || ci_contains(s->name, "torbox") ||
      ci_contains(s->title, "torbox"))
    return 1;
  if (ci_word(s->addon, "tb") || ci_word(s->name, "tb"))
    return 1;
  if (ci_contains(s->name, "[tb+]") || ci_contains(s->title, "[tb+]") ||
      has_ci_tok(s->name, "tb+") || has_ci_tok(s->title, "tb+"))
    return 1;
  if (ci_contains(s->name, "[tb") && strstr(s->name, "\xe2\x9a\xa1"))
    return 1;
  if (ci_contains(s->title, "[tb") && strstr(s->title, "\xe2\x9a\xa1"))
    return 1;
  return 0;
}

int stream_match_is_cached_torbox(const Stream *s) {
  if (!s || s->p2p || !s->url[0]) return 0;
  if (strncmp(s->url, "http://", 7) != 0 && strncmp(s->url, "https://", 8) != 0) return 0;
  if (has_uncached_marker(s->name) || has_uncached_marker(s->title)) return 0;
  if (has_other_debrid(s->addon, s->name, s->title)) return 0;
  if (!has_torbox_signal(s)) return 0;
  return 1;
}

int stream_match_is_torrentio_torbox(const Stream *s) {
  if (!stream_match_is_cached_torbox(s)) return 0;
  return ci_contains(s->addon, "torrentio");
}

int stream_match_alt_rank(const Stream *s) {
  if (!s || !s->addon[0]) return 0;
  if (ci_contains(s->addon, "torrentio") || ci_contains(s->name, "torrentio") ||
      ci_contains(s->url, "torrentio"))
    return 0;
  if (ci_contains(s->addon, "stremthru")) return 1;
  if (ci_contains(s->addon, "aiostreams")) return 2;
  return 0;
}

static int sizes_within_2pct(double a, double b) {
  if (a <= 0 || b <= 0) return 0;
  double hi = a > b ? a : b;
  return fabs(a - b) <= 0.02 * hi;
}

int stream_match_same_file(const Stream *picked, const Stream *alt) {
  if (!picked || !alt) return 0;
  if (!picked->filename[0] || !alt->filename[0]) return 0;
  if (strcmp(picked->filename, alt->filename) != 0) return 0;
  if (!stream_match_is_cached_torbox(picked) || !stream_match_is_cached_torbox(alt)) return 0;
  if (!stream_match_alt_rank(alt)) return 0;
  if (picked->hash[0] && alt->hash[0] && strcasecmp(picked->hash, alt->hash) != 0) return 0;
  if (picked->size > 0 && alt->size > 0) return picked->size == alt->size;
  double pSi = 0, pBin = 0, aSi = 0, aBin = 0;
  if (!stream_size_pair(picked, &pSi, &pBin) || !stream_size_pair(alt, &aSi, &aBin)) return 0;
  /* Torrentio labels GiB as "GB" (e.g. 7.66 GB for 8,225,006,880 B), while some
     addons use true SI GB. Match if SI-to-SI, binary-to-binary, or label-to-exact agrees
     within 2 % under the label's SI or binary interpretation. */
  return sizes_within_2pct(pSi, aSi) || sizes_within_2pct(pBin, aBin) ||
         sizes_within_2pct(pSi, aBin) || sizes_within_2pct(pBin, aSi);
}

int stream_match_size_ok(const Stream *picked, long long actualBytes) {
  if (!picked || actualBytes <= 0) return 1;
  double a = (double)actualBytes;
  if (picked->size > 0) return a == picked->size;
  double pSi = 0, pBin = 0;
  if (!stream_size_pair(picked, &pSi, &pBin)) return 1;
  return sizes_within_2pct(pSi, a) || sizes_within_2pct(pBin, a);
}

static int same_remembered(const Stream *picked, const Stream *rem) {
  if (!picked || !rem || !rem->url[0]) return 0;
  if (strcmp(picked->url, rem->url) == 0) return 1;
  if (picked->addon[0] && rem->addon[0] && picked->filename[0] && rem->filename[0] &&
      strcmp(picked->addon, rem->addon) == 0 && strcmp(picked->filename, rem->filename) == 0)
    return 1;
  return 0;
}

int stream_match_pick_alt(const Stream *picked, const Stream *const *cands, int n,
                          const Stream *remembered, int hasSavedResume, int isResumeRow) {
  if (!picked || !cands || n <= 0) return -1;
  if (isResumeRow || hasSavedResume) return -1;
  if (!stream_match_is_torrentio_torbox(picked)) return -1;
  if (same_remembered(picked, remembered)) return -1;
  int bestIdx = -1, bestRank = 99;
  for (int i = 0; i < n; i++) {
    const Stream *c = cands[i];
    if (!c) continue;
    int r = stream_match_alt_rank(c);
    if (!r || r >= bestRank) continue;
    if (!stream_match_same_file(picked, c)) continue;
    bestRank = r;
    bestIdx = i;
    if (bestRank == 1) break;
  }
  return bestIdx;
}

const char *stream_match_alt_timeout(int hasCache, int cacheReady, int resolving,
                                     int hasMedia, int live, int converting,
                                     double elapsedSec) {
  if (live || elapsedSec < 0) return NULL;
  if (hasCache) {
    if (!cacheReady && elapsedSec >= 3.0) return "timeout";
    return NULL;
  }
  if (converting) return NULL;
  if (resolving && elapsedSec >= 4.0) return "link_timeout";
  if (!hasMedia && elapsedSec >= 12.0) return "prepare_timeout";
  return NULL;
}
