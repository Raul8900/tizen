/* The best stream for this TV: Settings > Playback > "Play the best stream automatically". Play starts,
   without the list, the stream that suits this TV and this connection. What the TV can show and decode is
   asked once (its panel, HDR / Dolby Vision, the codecs its media engine takes), the connection is measured
   once when the setting is switched on. Each stream is read from its own text: resolution, HDR, audio,
   source, size (with the running time: its bitrate), seeds. Debrid files are taken at the best quality the
   TV and the line carry, torrents need live peers. The scoring is the web app's, number for number. */
#include "core/best.h"
#include "core/i18n.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <ctype.h>
#ifndef SB_BEST_PURE
#include "core/app.h"
#include "core/json.h"
#include "core/net.h"
#include "core/store.h"
#include "platform/plat.h"
#include <pthread.h>
#include <time.h>
#include <SDL2/SDL.h>
#endif

/* ---- reading the text ----------------------------------------------------------------------------- */
/* \b as the web reads it: letters, digits and _ are word characters, everything else (UTF-8 bytes included) is not */
static int wch(unsigned char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }
static int is_dig(unsigned char c) { return c >= '0' && c <= '9'; }
static int word_at(const char *s, const char *p, size_t n, int before, int after) { return (!before || p == s || !wch((unsigned char)p[-1])) && (!after || !wch((unsigned char)p[n])); }
static int find_w(const char *s, const char *w, int before, int after) { size_t n = strlen(w); for (const char *p = s; (p = strstr(p, w)); p++) if (word_at(s, p, n, before, after)) return 1; return 0; }
static int has_word(const char *s, const char *w) { return find_w(s, w, 1, 1); }
static void lower(const char *s, char *out, size_t cap) { size_t i = 0; for (; s[i] && i + 1 < cap; i++) { unsigned char c = (unsigned char)s[i]; out[i] = (char)(c >= 'A' && c <= 'Z' ? c + 32 : c); } out[i] = 0; }
static void blank(char *s, const char *set) { for (; *s; s++) if (strchr(set, *s)) *s = ' '; }
/* after p: an optional space, then an optional dash (the web's " ?-?") */
static const char *opt_sp_dash(const char *p) { if (*p == ' ') p++; if (*p == '-') p++; return p; }

/* JavaScript's \s, in UTF-8: the length of the space at p, 0 when none */
static int js_space(const unsigned char *p) {
  if (*p == ' ' || (*p >= 9 && *p <= 13)) return 1;
  if (p[0] == 0xc2 && p[1] == 0xa0) return 2;
  if (p[0] == 0xe1 && p[1] == 0x9a && p[2] == 0x80) return 3;
  if (p[0] == 0xe2 && p[1] == 0x80 && ((p[2] >= 0x80 && p[2] <= 0x8a) || p[2] == 0xa8 || p[2] == 0xa9 || p[2] == 0xaf)) return 3;
  if (p[0] == 0xe2 && p[1] == 0x81 && p[2] == 0x9f) return 3;
  if (p[0] == 0xe3 && p[1] == 0x80 && p[2] == 0x80) return 3;
  if (p[0] == 0xef && p[1] == 0xbb && p[2] == 0xbf) return 3;
  return 0;
}
/* everything the addon says about a stream, as the web joins it: spaces folded, at most 600 UTF-16 units */
void best_stream_info(const Stream *s, char *out, size_t cap) {
  char raw[1200]; snprintf(raw, sizeof raw, "%s %s %s", s->name[0] ? s->name : s->addon, s->title, s->filename);
  size_t o = 0; int units = 0, sp = 0; const unsigned char *p = (const unsigned char *)raw;
  while (*p == ' ' || js_space(p)) p += js_space(p);
  while (*p && o + 5 < cap) {
    int k = js_space(p); if (k) { sp = 1; p += k; continue; }
    if (sp) { if (units >= 600) break; out[o++] = ' '; units++; sp = 0; }
    int len = *p < 0x80 ? 1 : *p >= 0xf0 ? 4 : *p >= 0xe0 ? 3 : *p >= 0xc0 ? 2 : 1, u = len == 4 ? 2 : 1;
    if (units + u > 600) break;
    for (int i = 0; i < len && p[i]; i++) out[o++] = (char)p[i];
    p += len; units += u;
  }
  out[o] = 0;
}

const char *best_res_of(const char *label) {
  char s[2048]; lower(label, s, sizeof s);
  if (strstr(s, "2160p") || has_word(s, "4k") || has_word(s, "uhd")) return "4K";
  if (strstr(s, "1440p") || has_word(s, "2k")) return "1440p";
  if (strstr(s, "1080p") || has_word(s, "fhd")) return "1080p";
  if (strstr(s, "720p")) return "720p";
  if (strstr(s, "576p") || strstr(s, "480p") || has_word(s, "sd")) return "SD";
  return "";
}
void best_hdr_of(const char *label, char *out, size_t cap) {
  char s[2048]; lower(label, s, sizeof s); blank(s, "._");
  int dv = has_word(s, "dv") || has_word(s, "dovi") || has_word(s, "dolby vision") || has_word(s, "dolbyvision");
  const char *h = (strstr(s, "hdr10+") || strstr(s, "hdr10 +") || strstr(s, "hdr10plus") || strstr(s, "hdr10 plus") || find_w(s, "hdr10p", 0, 1)) ? "HDR10+"
    : has_word(s, "hdr10") ? "HDR10" : (has_word(s, "hdr") && !dv) ? "HDR" : has_word(s, "hlg") ? "HLG" : "";
  snprintf(out, cap, "%s%s%s", dv ? "DV" : "", dv && *h ? " · " : "", h);
}
/* "dts", the web's " ?-?", then what must follow (and a word end after it when asked) */
static int dts_then(const char *s, const char *tail, int end) {
  size_t n = strlen(tail);
  for (const char *p = s; (p = strstr(p, "dts")); p++) { const char *q = opt_sp_dash(p + 3); if (!strncmp(q, tail, n) && (!end || !wch((unsigned char)q[n]))) return 1; }
  return 0;
}
static int dts_hd_ma(const char *s) {
  for (const char *p = s; (p = strstr(p, "dts")); p++) { const char *q = opt_sp_dash(p + 3); if (!strncmp(q, "hd", 2) && !strncmp(opt_sp_dash(q + 2), "ma", 2)) return 1; }
  return 0;
}
/* "dd" / "aac" then " ?[257] ?[01]" (5.1 written as 5 1, 51...), with the web's word ends when asked */
static int codec_ch(const char *s, const char *w, int bounds) {
  size_t n = strlen(w);
  for (const char *p = s; (p = strstr(p, w)); p++) {
    if (bounds && p > s && wch((unsigned char)p[-1])) continue;
    const char *q = p + n; if (*q == ' ') q++; if (*q != '2' && *q != '5' && *q != '7') continue; q++; if (*q == ' ') q++; if (*q != '0' && *q != '1') continue; q++;
    if (!bounds || !wch((unsigned char)*q)) return 1;
  }
  return 0;
}
void best_audio_of(const char *label, char *out, size_t cap) {
  char s[2048]; lower(label, s, sizeof s); blank(s, "._");
  const char *au = "";
  if (strstr(s, "truehd")) au = "TrueHD"; else if (dts_then(s, "x", 1)) au = "DTS:X"; else if (dts_hd_ma(s) || dts_then(s, "ma", 1)) au = "DTS-HD MA";
  else if (dts_then(s, "hd", 0)) au = "DTS-HD"; else if (has_word(s, "dts")) au = "DTS";
  else if (find_w(s, "ddp", 1, 0) || strstr(s, "dd+") || strstr(s, "eac3") || strstr(s, "e-ac3") || strstr(s, "eac-3") || strstr(s, "e-ac-3") || strstr(s, "dolby digital plus")) au = "EAC3";
  else if (has_word(s, "dd") || codec_ch(s, "dd", 1) || has_word(s, "ac3") || has_word(s, "ac-3") || strstr(s, "dolby digital")) au = "AC3";
  else if (has_word(s, "aac") || codec_ch(s, "aac", 0) || strstr(s, "aac2")) au = "AAC"; else if (has_word(s, "opus")) au = "Opus"; else if (has_word(s, "flac")) au = "FLAC"; else if (has_word(s, "mp3")) au = "MP3";
  int atmos = strstr(s, "atmos") != NULL; char a[24]; snprintf(a, sizeof a, "%s%s%s", au, *au && atmos ? " " : "", atmos ? "Atmos" : "");
  /* channels: the first "5 1" not glued to another number */
  char ch[8] = "";
  if (*a) for (const char *p = s; *p; p++) if (p[0] >= '1' && p[0] <= '9' && (p == s || (!is_dig((unsigned char)p[-1]) && p[-1] != '.')) && (p[1] == ' ' || p[1] == '.') && (p[2] == '0' || p[2] == '1') && !is_dig((unsigned char)p[3])) { snprintf(ch, sizeof ch, "%c.%c", p[0], p[2]); break; }
  snprintf(out, cap, "%s%s%s", a, ch[0] ? " " : "", ch);
}
/* the file size in MB from "29.26 GB", "700 MB", "1,4 GiB" */
double best_label_mb(const char *t) {
  for (const char *p = t; *p; p++) {
    if (!is_dig((unsigned char)*p)) continue;
    const char *q = p; while (is_dig((unsigned char)*q)) q++;
    if ((*q == '.' || *q == ',') && is_dig((unsigned char)q[1])) { q++; while (is_dig((unsigned char)*q)) q++; }
    const char *e = q; while (*e == ' ') e++;
    char u[4] = { 0 }; for (int i = 0; i < 3 && e[i]; i++) u[i] = (char)(e[i] >= 'A' && e[i] <= 'Z' ? e[i] + 32 : e[i]);
    int ul = !strncmp(u, "gb", 2) ? 2 : !strncmp(u, "gib", 3) ? 3 : !strncmp(u, "mb", 2) ? 2 : !strncmp(u, "mib", 3) ? 3 : 0;
    if (!ul || wch((unsigned char)e[ul])) continue;
    char num[48]; size_t n = (size_t)(q - p) < sizeof num - 1 ? (size_t)(q - p) : sizeof num - 1; memcpy(num, p, n); num[n] = 0; char *c = strchr(num, ','); if (c) *c = '.';
    double v = atof(num); return u[0] == 'g' ? v * 1024 : v;
  }
  return 0;
}
static int ci_eq(const char *p, const char *w) { for (; *w; p++, w++) { char c = *p >= 'A' && *p <= 'Z' ? *p + 32 : *p; if (c != *w) return 0; } return 1; }
static int num_at(const char *p) { long v = 0; while (is_dig((unsigned char)*p) && v < 100000000) v = v * 10 + (*p++ - '0'); return (int)v; }
/* the seeds a torrent stream announces ("👤 484", "Seeders: 12", "12 seeds"), -1 when it does not say */
static int seeds_of(const char *t) {
  for (const char *p = t; (p = strstr(p, "\xf0\x9f\x91\xa4")); p++) { const char *q = p + 4; while (*q == ' ') q++; if (is_dig((unsigned char)*q)) return num_at(q); }
  for (const char *p = t; *p; p++) {
    if (!ci_eq(p, "seed") || (p > t && wch((unsigned char)p[-1]))) continue;
    const char *q = p + 4; if (ci_eq(q, "er")) q += 2; if (*q == 's' || *q == 'S') q++; while (*q == ' ') q++; if (*q == ':' || *q == '=') q++; while (*q == ' ') q++;
    if (is_dig((unsigned char)*q)) return num_at(q);
  }
  for (const char *p = t; *p; p++) { if (!is_dig((unsigned char)*p)) continue; const char *q = p; while (is_dig((unsigned char)*q)) q++; while (*q == ' ') q++; if (ci_eq(q, "seed")) return num_at(p); }
  return -1;
}
static int res_n(const char *r) { return !strcmp(r, "4K") ? 2160 : !strcmp(r, "1440p") ? 1440 : !strcmp(r, "1080p") ? 1080 : !strcmp(r, "720p") ? 720 : !strcmp(r, "SD") ? 480 : 0; }
static double by_res(int r, double r2160, double r1440, double r1080, double r720, double r480) { return r == 2160 ? r2160 : r == 1440 ? r1440 : r == 1080 ? r1080 : r == 720 ? r720 : r480; }
/* Number#toFixed(1): half-way cases round up on the exact decimal value, as the web shows sizes */
static void to_fixed1(double v, char *out, size_t cap) {
  char b[64]; snprintf(b, sizeof b, "%.20f", v); char *d = strchr(b, '.'); if (!d) { snprintf(out, cap, "%s.0", b); return; }
  int up = d[2] >= '5'; d[2] = 0;
  if (up) { char *p = d + 1; for (;;) { if (p == d) p--; if (p < b) { memmove(b + 1, b, strlen(b) + 1); b[0] = '1'; break; } if (*p == '9') { *p = '0'; p--; continue; } (*p)++; break; } }
  snprintf(out, cap, "%s", b);
}

/* another track named beside a DTS / TrueHD one ("DTS-HD MA 5.1 + AC3", "TrueHD Atmos / DD 5.1"): the file has a
   sound this TV plays */
static int other_audio(const char *l) {
  return find_w(l, "ddp", 1, 0) || strstr(l, "dd+") || strstr(l, "eac3") || strstr(l, "e ac3") || strstr(l, "dolby digital") || has_word(l, "dd") || codec_ch(l, "dd", 1)
    || has_word(l, "ac3") || has_word(l, "aac") || codec_ch(l, "aac", 0) || has_word(l, "mp3") || has_word(l, "opus") || has_word(l, "flac");
}

/* ---- the score ------------------------------------------------------------------------------------ */
/* One stream for this TV, as one sum: the picture it gives here (capped at the panel), its source, audio and
   bitrate, minus a little for whatever needs the TV's fallback (Dolby Vision on a panel without it plays its HDR
   / SDR base, HDR is tone-mapped, a DTS / TrueHD track leans on the file's other tracks), plus how surely it
   plays (a debrid file is there, a torrent has its seeds). Only what can't play at all is left out: cams, debrid
   files not cached yet, torrents without peers. */
/* the languages a stream's text names (its audio, as addons write it: words, short tags, flags), against the user's
   audio and subtitle languages from the settings: a stream in the user's language first; one naming only others (a
   Russian dub for a French viewer) last, played only when nothing else can be; none named, the original: as it was */
static char prefAudio[8], prefSubs[8];
void best_set_langs(const char *audio, const char *subs) { snprintf(prefAudio, sizeof prefAudio, "%s", audio ? audio : ""); snprintf(prefSubs, sizeof prefSubs, "%s", subs ? subs : ""); }
static const struct { const char *code, *w[9], *flag, *flag2; } LANG[] = {
  { "eng", { "english", "eng", NULL }, "\xf0\x9f\x87\xac\xf0\x9f\x87\xa7", "\xf0\x9f\x87\xba\xf0\x9f\x87\xb8" },
  { "fre", { "french", "fre", "fra", "vf", "vff", "vfq", "vfi", "truefrench", "francais" }, "\xf0\x9f\x87\xab\xf0\x9f\x87\xb7", NULL },
  { "spa", { "spanish", "spa", "esp", "castellano", "latino", "espanol", NULL }, "\xf0\x9f\x87\xaa\xf0\x9f\x87\xb8", "\xf0\x9f\x87\xb2\xf0\x9f\x87\xbd" },
  { "ger", { "german", "ger", "deu", "deutsch", NULL }, "\xf0\x9f\x87\xa9\xf0\x9f\x87\xaa", NULL },
  { "ita", { "italian", "ita", "italiano", NULL }, "\xf0\x9f\x87\xae\xf0\x9f\x87\xb9", NULL },
  { "por", { "portuguese", "por", "dublado", "portugues", NULL }, "\xf0\x9f\x87\xb5\xf0\x9f\x87\xb9", "\xf0\x9f\x87\xa7\xf0\x9f\x87\xb7" },
  { "rus", { "russian", "rus", NULL }, "\xf0\x9f\x87\xb7\xf0\x9f\x87\xba", NULL },
  { "ukr", { "ukrainian", "ukr", NULL }, "\xf0\x9f\x87\xba\xf0\x9f\x87\xa6", NULL },
  { "pol", { "polish", "pol", "lektor", NULL }, "\xf0\x9f\x87\xb5\xf0\x9f\x87\xb1", NULL },
  { "tur", { "turkish", "tur", NULL }, "\xf0\x9f\x87\xb9\xf0\x9f\x87\xb7", NULL },
  { "ara", { "arabic", "ara", NULL }, "\xf0\x9f\x87\xb8\xf0\x9f\x87\xa6", NULL },
  { "dut", { "dutch", "nld", NULL }, "\xf0\x9f\x87\xb3\xf0\x9f\x87\xb1", NULL },
  { "hin", { "hindi", "hin", NULL }, "\xf0\x9f\x87\xae\xf0\x9f\x87\xb3", NULL },
  { "jpn", { "japanese", "jpn", NULL }, "\xf0\x9f\x87\xaf\xf0\x9f\x87\xb5", NULL },
  { "kor", { "korean", "kor", NULL }, "\xf0\x9f\x87\xb0\xf0\x9f\x87\xb7", NULL },
  { "chi", { "chinese", "chi", "mandarin", NULL }, "\xf0\x9f\x87\xa8\xf0\x9f\x87\xb3", NULL },
  { "swe", { "swedish", "swe", NULL }, "\xf0\x9f\x87\xb8\xf0\x9f\x87\xaa", NULL },
  { "heb", { "hebrew", "heb", NULL }, "\xf0\x9f\x87\xae\xf0\x9f\x87\xb1", NULL },
  /* (no short tag that is also a word in titles: dan, fin, nor, ind, per, vie, rum, gre, bul, ces, romana) */
  { "hun", { "hungarian", "hun", "magyar", NULL }, "\xf0\x9f\x87\xad\xf0\x9f\x87\xba", NULL },
  { "cze", { "czech", "cze", "cz", "cesky", NULL }, "\xf0\x9f\x87\xa8\xf0\x9f\x87\xbf", NULL },
  { "slo", { "slovak", "slk", "slovensky", NULL }, "\xf0\x9f\x87\xb8\xf0\x9f\x87\xb0", NULL },
  { "rum", { "romanian", "ron", NULL }, "\xf0\x9f\x87\xb7\xf0\x9f\x87\xb4", NULL },
  { "gre", { "greek", "ell", NULL }, "\xf0\x9f\x87\xac\xf0\x9f\x87\xb7", NULL },
  { "bul", { "bulgarian", NULL }, "\xf0\x9f\x87\xa7\xf0\x9f\x87\xac", NULL },
  { "srp", { "serbian", "srp", "srpski", NULL }, "\xf0\x9f\x87\xb7\xf0\x9f\x87\xb8", NULL },
  { "hrv", { "croatian", "hrv", "hrvatski", NULL }, "\xf0\x9f\x87\xad\xf0\x9f\x87\xb7", NULL },
  { "dan", { "danish", "dansk", NULL }, "\xf0\x9f\x87\xa9\xf0\x9f\x87\xb0", NULL },
  { "nor", { "norwegian", "norsk", NULL }, "\xf0\x9f\x87\xb3\xf0\x9f\x87\xb4", NULL },
  { "fin", { "finnish", "suomi", NULL }, "\xf0\x9f\x87\xab\xf0\x9f\x87\xae", NULL },
  { "ind", { "indonesian", NULL }, "\xf0\x9f\x87\xae\xf0\x9f\x87\xa9", NULL },
  { "vie", { "vietnamese", NULL }, "\xf0\x9f\x87\xbb\xf0\x9f\x87\xb3", NULL },
  { "per", { "persian", "farsi", NULL }, "\xf0\x9f\x87\xae\xf0\x9f\x87\xb7", NULL } };
#define NLANG (int)(sizeof LANG / sizeof LANG[0])
typedef unsigned long long LangSet; /* one bit a language (32 of them now: past an int's bits soon) */
static LangSet langs_named(const char *raw, const char *l) { LangSet m = 0; for (int i = 0; i < NLANG; i++) { int f = 0;
    for (int k = 0; k < 9 && LANG[i].w[k] && !f; k++) if (has_word(l, LANG[i].w[k])) f = 1;
    if (!f && LANG[i].flag && strstr(raw, LANG[i].flag)) f = 1; if (!f && LANG[i].flag2 && strstr(raw, LANG[i].flag2)) f = 1;
    if (f) m |= 1ull << i; } return m; }
static int lang_index(const char *code) { for (int i = 0; i < NLANG; i++) if (code && !strcmp(LANG[i].code, code)) return i; return -1; }
static int lang_score(const char *raw, const char *l) { int ia = lang_index(prefAudio), is = lang_index(prefSubs), ie = lang_index("eng"); if (ia < 0) ia = ie; /* (no audio language set: English) */
  LangSet m = langs_named(raw, l); int multi = has_word(l, "multi") || has_word(l, "dual") || strstr(l, "multi audio") != NULL, sc = 0;
  if (ia >= 0 && m) { if (m & (1ull << ia)) sc += 60; else if (ie >= 0 && (m & (1ull << ie))) sc += 0; else if (multi) sc -= 20; else sc -= 160; } /* the user's audio named: first; else English (as one with none named, the original); only others named: last */
  if (is >= 0 && is != ia) { const char *sw[] = { "vost", "vostfr", "subbed", "subs", "sub", NULL }; int subWord = 0; for (int k = 0; sw[k]; k++) if (has_word(l, sw[k])) subWord = 1; if (subWord && (m & (1ull << is))) sc += 12; }
  return sc; }
static int rate(const Stream *s, const TvCaps *c, double mbps, double dur, BestRate *o, int *resOut) {
  char t[2048], l[2048]; best_stream_info(s, t, sizeof t); lower(t, l, sizeof l); blank(l, "._-[]()");
  int p2p = s->p2p;
  static const char *CAM[] = { "cam", "camrip", "hdcam", "ts", "hdts", "telesync", "tc", "telecine", "scr", "screener", "dvdscr" };
  for (size_t i = 0; i < sizeof CAM / sizeof CAM[0]; i++) if (has_word(l, CAM[i])) return 0;
  if (!p2p) { char nt[1100], raw[1100]; snprintf(raw, sizeof raw, "%s %s", s->name, s->title); lower(raw, nt, sizeof nt); /* debrid, not in the cloud yet */
    if (strstr(nt, "download]") || strstr(nt, "uncached") || strstr(nt, "needs to download") || strstr(nt, "\xe2\x8f\xb3")) return 0; }
  int sd = p2p ? seeds_of(t) : -1; if (p2p && sd >= 0 && sd < 8) return 0; /* a torrent needs a healthy swarm: a thin one stalls */
  const char *rl = best_res_of(t); int r = res_n(rl), rr = r ? r : 720; char hd[32], au[32], a0[32]; best_hdr_of(t, hd, sizeof hd); best_audio_of(t, au, sizeof au);
  snprintf(a0, sizeof a0, "%s", au); { char *sp = strchr(a0, ' '); if (sp) *sp = 0; }
  if (r > (c->maxRes ? c->maxRes : 1080)) return 0; /* above the panel's resolution: the TV fails to play it */
  double sc = by_res(rr, 400, 340, 300, 200, 80);
  if (!r) sc -= 40;
  sc += strstr(l, "remux") ? 30 : (strstr(l, "bluray") || strstr(l, "blu ray") || strstr(l, "bdrip") || strstr(l, "brrip")) ? 24 : (strstr(l, "webdl") || strstr(l, "web dl") || strstr(l, "webrip") || has_word(l, "web")) ? 20 : strstr(l, "hdtv") ? 4 : 0;
  if (hd[0]) sc += c->hdr ? 12 : -10;
  int dv = has_word(l, "dv") || has_word(l, "dovi") || has_word(l, "dolby vision"); if (dv) sc += c->dv ? 20 : (strstr(l, "hdr") ? -5 : -30); /* the TV's own Dolby Vision first; without it the HDR base plays */
  int dm = best_dts_mode(), dts = dm != 2 && strstr(au, "DTS") != NULL, thd = strstr(au, "TrueHD") != NULL, cdts = dm == 1 ? 0 : c->dts; /* DTS: Off, neither favoured nor avoided; Convert, it will be; Auto, what was found out */
  int mute = ((dts && !cdts && dm != 1) || (thd && !c->truehd)) && !other_audio(l); /* nothing else named: the sound is the one this TV can't decode (DTS set to Convert: it will be) */
  if ((dts && cdts) || (thd && c->truehd)) sc += 16; /* the TV decodes the special track: the best sound it can give */
  else if (dts || thd) sc -= 45;                       /* the file's other tracks have to stand in */
  else if (!strcmp(a0, "EAC3")) sc += 14; else if (!strcmp(a0, "AC3")) sc += 12; else if (!strcmp(a0, "AAC")) sc += 8; else if (!strcmp(a0, "Opus") || !strcmp(a0, "FLAC")) sc -= 15;
  if (strstr(au, "Atmos")) sc += 6;
  int nodec = 0; if (has_word(l, "av1") && !c->av1) { sc -= 200; nodec = 1; } /* nothing to fall back to: the picture won't decode */
  { int ten = has_word(l, "10bit") || strstr(l, "10 bit") || has_word(l, "hi10") || has_word(l, "hi10p"), hevc = has_word(l, "x265") || has_word(l, "hevc") || has_word(l, "h265") || strstr(l, "h 265");
    int avc = has_word(l, "x264") || has_word(l, "h264") || strstr(l, "h 264") || has_word(l, "avc");
    if ((has_word(l, "hi10") || has_word(l, "hi10p") || (ten && avc)) && !hevc) return 0; /* 10-bit H.264 (Hi10P, common in anime): no TV's decoder takes it, the player only fails */
    if (hevc && ten && best_fmt_avoided(FMT_HEVC10)) return 0; } /* (HEVC 10-bit this TV refused twice) */
  sc += lang_score(t, l); /* the user's languages (settings) */
  double mb = best_label_mb(t), need = mb ? mb * 8 / (dur * 60) : by_res(rr, 22, 12, 8, 4, 2);
  if (mb) sc += fmin(18, need / by_res(rr, 20, 10, 6, 3, 1.5) * 8); /* more bitrate for the same picture: better */
  double line = mbps ? mbps : (p2p ? 40 : 100), cap = p2p ? fmin(line, sd > 0 ? 2 + sd * 0.8 : 4) : line; /* a swarm gives roughly 0.8 Mbps a seed (1.5 promised too much: an anime swarm far away, a few seeds, crawled) */
  sc += p2p ? (sd < 0 ? -80 : fmin(45, 7 * log(sd + 1) / M_LN2) - 35) : 40; /* seeds unknown: its health can't be told */
  if (!o) return 1;
  o->s = s; o->sc = sc; o->need = need; o->cap = cap; o->mute = mute; o->nodec = nodec; if (resOut) *resOut = r;
  /* the summary: "4K  ·  DV HDR10  ·  EAC3 Atmos 5.1  ·  29.3 GB  ·  484 seeds" */
  char parts[5][48]; int np = 0;
  if (*rl) snprintf(parts[np++], 48, "%s", rl);
  if (hd[0]) { char h2[32]; size_t k = 0; for (const char *p = hd; *p && k + 1 < sizeof h2; ) { if (!strncmp(p, " \xc2\xb7 ", 4)) { h2[k++] = ' '; p += 4; } else h2[k++] = *p++; } h2[k] = 0; snprintf(parts[np++], 48, "%s", h2); }
  if (au[0]) snprintf(parts[np++], 48, "%s", au);
  if (mb) { if (mb >= 1024) { char f[32]; to_fixed1(mb / 1024, f, sizeof f); snprintf(parts[np++], 48, "%s GB", f); } else snprintf(parts[np++], 48, "%.0f MB", floor(mb + 0.5)); }
  if (p2p) { if (sd >= 0) { char n[16]; snprintf(n, sizeof n, "%d", sd); snprintf(parts[np++], 48, "%s", T1("{n} seeds", "n", n)); } } else snprintf(parts[np++], 48, "%s", T("Direct"));
  size_t k = 0; o->sum[0] = 0; for (int i = 0; i < np; i++) k += snprintf(o->sum + k, k < sizeof o->sum ? sizeof o->sum - k : 0, "%s%s", i ? "  \xc2\xb7  " : "", parts[i]);
  return 1;
}
static const TvCaps FALLBACK = { 1080, 0, 0, 0, 0, 0 };
/* c NULL: the kept caps, else a 1080p panel (a caller asking only for the summary line); mbps < 0: the measured speed */
int best_rate(const Stream *s, const TvCaps *c, double mbps, double durMin, BestRate *out) {
  if (!c) c = best_caps(); if (!c) c = &FALLBACK; if (mbps < 0) mbps = best_net_mbps();
  return rate(s, c, mbps, durMin, out, NULL); }
/* what a list shows of a stream (the player's sources): its facts, size and source, the release's name, and the one
   thing that matters most for this TV, if any (out: it won't play here at all). Read as the score reads it */
static const char *const LANG2[] = { "EN", "FR", "ES", "DE", "IT", "PT", "RU", "UK", "PL", "TR", "AR", "NL", "HI", "JA", "KO", "ZH", "SV", "HE", "HU", "CS", "SK", "RO", "EL", "BG", "SR", "HR", "DA", "NO", "FI", "ID", "VI", "FA" };
static void rel_name(const Stream *s, char *out, size_t cap) { /* the release: the file's name, else the title's line most like one (dots, digits, no spaces) */
  if (s->filename[0]) { snprintf(out, cap, "%s", s->filename); return; }
  const char *best = NULL; int bl = 0, bs = -1; const char *p = s->title;
  while (*p) { const char *e = strchr(p, '\n'); int l = e ? (int)(e - p) : (int)strlen(p), sc = 0, sp = 0; for (int i = 0; i < l; i++) { if (p[i] == '.') sc += 2; else if (is_dig((unsigned char)p[i])) sc++; else if (p[i] == ' ') sp++; }
    sc -= sp * 2; if (l > 8 && sc > bs) { bs = sc; best = p; bl = l; } if (!e) break; p = e + 1; }
  if (best && bs >= 4) { snprintf(out, cap, "%.*s", bl, best); return; }
  out[0] = 0; }
void best_facts(const Stream *s, const TvCaps *c, double mbps, double durMin, BestFacts *f) {
  memset(f, 0, sizeof *f); if (!c) c = best_caps(); if (!c) c = &FALLBACK; if (mbps < 0) mbps = best_net_mbps(); if (durMin <= 0) durMin = 110;
  char t[2048], l[2048]; best_stream_info(s, t, sizeof t); lower(t, l, sizeof l); blank(l, "._-[]()");
  const char *rl = best_res_of(t); int r = res_n(rl); char hd[32], au[32]; best_hdr_of(t, hd, sizeof hd); best_audio_of(t, au, sizeof au);
  { char h2[32]; size_t k = 0; for (const char *p = hd; *p && k + 1 < sizeof h2; ) { if (!strncmp(p, " \xc2\xb7 ", 4)) { h2[k++] = ' '; p += 4; } else h2[k++] = *p++; } h2[k] = 0; snprintf(hd, sizeof hd, "%s", h2); }
  /* the languages it names (as the score reads them), three at most; "Multi" when it says so and names none */
  char lg[32] = ""; { LangSet m = langs_named(t, l); int n = 0; size_t o = 0; for (int i = 0; i < NLANG && n < 3; i++) if (m & (1ull << i)) { o += snprintf(lg + o, sizeof lg - o, "%s%s", n ? " " : "", LANG2[i]); n++; }
    if (!n && (has_word(l, "multi") || has_word(l, "dual"))) snprintf(lg, sizeof lg, "Multi"); }
  const char *parts[4]; int np = 0; if (*rl) parts[np++] = rl; if (hd[0]) parts[np++] = hd; if (au[0]) parts[np++] = au; if (lg[0]) parts[np++] = lg;
  { size_t k = 0; for (int i = 0; i < np; i++) k += snprintf(f->facts + k, k < sizeof f->facts ? sizeof f->facts - k : 0, "%s%s", i ? "  \xc2\xb7  " : "", parts[i]); }
  double mb = best_label_mb(t); if (!mb && s->size > 0) mb = s->size / 1048576.0; int p2p = s->p2p, sd = p2p ? seeds_of(t) : -1;
  { char sz[24] = "", so[48]; if (mb >= 1024) { char g[16]; to_fixed1(mb / 1024, g, sizeof g); snprintf(sz, sizeof sz, "\xe2\x80\x8e%s GB", g); } else if (mb > 0) snprintf(sz, sizeof sz, "\xe2\x80\x8e%.0f MB", floor(mb + 0.5)); /* (a left-to-right mark first: in a right-to-left line the figure and its unit stay "61.7 GB") */
    if (p2p) { if (sd >= 0) { char n[16]; snprintf(n, sizeof n, "%d", sd); snprintf(so, sizeof so, "%s", T1("{n} seeds", "n", n)); } else snprintf(so, sizeof so, "%s", T("Torrents")); } else snprintf(so, sizeof so, "%s", T("Direct"));
    snprintf(f->meta, sizeof f->meta, "%s%s%s", sz, sz[0] ? "  \xc2\xb7  " : "", so); }
  rel_name(s, f->rel, sizeof f->rel);
  /* what matters most here, first: what won't play at all, then what is slow or loses something */
  static const char *CAM[] = { "cam", "camrip", "hdcam", "hdts", "telesync", "telecine", "screener", "dvdscr" };
  int cam = 0; for (size_t i = 0; i < sizeof CAM / sizeof CAM[0]; i++) if (has_word(l, CAM[i])) cam = 1;
  int ten = has_word(l, "10bit") || strstr(l, "10 bit") || has_word(l, "hi10") || has_word(l, "hi10p"), hevc = has_word(l, "x265") || has_word(l, "hevc") || has_word(l, "h265") || strstr(l, "h 265");
  int avc = has_word(l, "x264") || has_word(l, "h264") || strstr(l, "h 264") || has_word(l, "avc"), hi10 = (has_word(l, "hi10") || has_word(l, "hi10p") || (ten && avc)) && !hevc;
  int maxr = c->maxRes ? c->maxRes : 1080;
  int unc = 0; if (!p2p) { char nt[1100], raw[1100]; snprintf(raw, sizeof raw, "%s %s", s->name, s->title); lower(raw, nt, sizeof nt); unc = strstr(nt, "download]") || strstr(nt, "uncached") || strstr(nt, "needs to download") || strstr(nt, "\xe2\x8f\xb3"); }
  int dm = best_dts_mode(), dts = dm != 2 && strstr(au, "DTS") != NULL, thd = strstr(au, "TrueHD") != NULL, cdts = dm == 1 ? 1 : c->dts, mute = ((dts && !cdts) || (thd && !c->truehd)) && !other_audio(l);
  double need = mb ? mb * 8 / (durMin * 60) * (p2p ? 1.6 : 1.15) : 0, /* (the pick's own headroom: the warning agrees with it) */ line = mbps > 0 ? mbps : 0, cap = p2p ? (line > 0 ? fmin(line, sd > 0 ? 2 + sd * 0.8 : 4) : (sd > 0 ? 2 + sd * 0.8 : 0)) : line;
  char rb[16]; snprintf(rb, sizeof rb, "%dp", maxr >= 2160 ? 2160 : maxr);
  if (cam) { f->out = 1; snprintf(f->warn, sizeof f->warn, "%s", T("Camera recording")); }
  else if (hi10) { f->out = 1; snprintf(f->warn, sizeof f->warn, "%s", T("The video format isn\xe2\x80\x99t supported by this TV")); }
  else if (r > maxr) { f->out = 1; snprintf(f->warn, sizeof f->warn, "%s", T1("Above your TV\xe2\x80\x99s {r}", "r", rb)); }
  else if (has_word(l, "av1") && !c->av1) { f->out = 1; snprintf(f->warn, sizeof f->warn, "%s", T("This TV can\xe2\x80\x99t play AV1 video")); }
  else if (hevc && ten && best_fmt_avoided(FMT_HEVC10)) { f->out = 1; snprintf(f->warn, sizeof f->warn, "%s", T("This TV can\xe2\x80\x99t play HEVC 10-bit video")); }
  else if (unc) snprintf(f->warn, sizeof f->warn, "%s", T("Not cached yet: slow to start"));
  else if (p2p && sd >= 0 && sd < 8) snprintf(f->warn, sizeof f->warn, "%s", T("Few seeds: slow to start")); /* (how many is in its meta; a number here would need each language's plural forms) */
  else if (mute) snprintf(f->warn, sizeof f->warn, "%s", dts ? T("DTS sound: this TV can\xe2\x80\x99t play it") : T("This TV can\xe2\x80\x99t play this video\xe2\x80\x99s sound (DTS or TrueHD)"));
  else if (need > 0 && cap > 0 && need > cap) snprintf(f->warn, sizeof f->warn, "%s", T("Too heavy for your internet speed"));
}
/* The TV's own resolution first (never above it), lower pictures only after it, and only among streams the line
   carries without buffering: a file's average bitrate (its size over the running time) plus headroom must fit the
   speed measured when the setting was switched on: 15% for a direct (debrid) file, a steady line the player buffers
   ahead on (30% kept an 80 GB remux off a 100 Mbit/s TV that measures 90), 60% for a torrent, whose swarm is uneven. The first resolution with such a stream wins (its
   best one); when nothing fits anywhere, the lightest stream at the TV's resolution. */
const Stream *best_pick(const Stream *const *list, int n, double durMin, const TvCaps *c, double mbps, BestRate *out) {
  if (!c) { c = best_caps(); if (!c) c = &FALLBACK; }
  if (mbps < 0) mbps = best_net_mbps();
  if (durMin <= 0) durMin = 100;
  int mx = c->maxRes ? c->maxRes : 1080;
  BestRate *rs = n > 0 ? malloc(n * sizeof *rs) : NULL; int *tk = n > 0 ? malloc(n * sizeof *tk) : NULL, m = 0;
  if (n > 0 && (!rs || !tk)) { free(rs); free(tk); return NULL; } /* (no memory: no pick, the list as it is) */
  for (int i = 0; i < n; i++) { int res = 0; if (!list[i] || !list[i]->url[0] || !rate(list[i], c, mbps, durMin, &rs[m], &res)) continue; tk[m++] = res == mx ? 0 : 1 + (mx - res); }
  { /* what can play here first: a picture this TV won't decode (nodec: AV1 without its decoder) is left out while anything
       else can play (the resolution tiers below took such a file at the TV's own resolution over a playable one a tier
       down: a stream that never starts). Sound it can't decode (mute: DTS / TrueHD) stays a soft preference only: it is
       converted here and plays (the user's rule: no hard rules where there is a fallback) */
    int ok = 0; for (int i = 0; i < m; i++) if (!rs[i].nodec) ok = 1;
    if (ok) { int w = 0; for (int i = 0; i < m; i++) if (!rs[i].nodec) { rs[w] = rs[i]; tk[w] = tk[i]; w++; } m = w; }
    /* then a direct (debrid) file: always taken over a torrent, whatever their scores (it starts at once, never waits on a swarm) */
    int direct = 0; for (int i = 0; i < m; i++) if (!rs[i].s->p2p) direct = 1;
    if (direct) { int w = 0; for (int i = 0; i < m; i++) if (!rs[i].s->p2p) { rs[w] = rs[i]; tk[w] = tk[i]; w++; } m = w; } }
  const BestRate *best = NULL;
  /* tiers in order; inside one, the first best score (the web's stable sort) */
  for (int done = 0, cur = -1; !best && !done; ) {
    int next = -1; for (int i = 0; i < m; i++) if (tk[i] > cur && (next < 0 || tk[i] < next)) next = tk[i];
    if (next < 0) { done = 1; break; } cur = next;
    for (int i = 0; i < m; i++) if (tk[i] == cur && rs[i].need * (rs[i].s->p2p ? 1.6 : 1.15) <= rs[i].cap && (!best || rs[i].mute < best->mute || (rs[i].mute == best->mute && rs[i].sc > best->sc))) best = &rs[i];
  }
  if (!best && m) { int top = tk[0]; for (int i = 1; i < m; i++) if (tk[i] < top) top = tk[i];
    for (int i = 0; i < m; i++) if (tk[i] == top && (!best || rs[i].mute < best->mute || (rs[i].mute == best->mute && (rs[i].need < best->need || (rs[i].need == best->need && rs[i].sc > best->sc))))) best = &rs[i]; }
  const Stream *s = best ? best->s : NULL; if (best && out) *out = *best;
  free(rs); free(tk); return s;
}

/* ---- an anime episode, English as the audio language ------------------------------------------------- */
/* The best copy of the episode with English sound (dual audio) first; none good enough: best_pick, unchanged. Only for
   a series the show info calls Animation from Japan, with the audio language set to English. File names count seasons
   and episodes in their own ways, so each is held against the show info first: the right episode before the quality. */
/* the episode asked for (from the show info): season, number, number counted from the show's first one, how many seasons; its title, the show's name and all titles in plain words */
typedef struct { int se, ep, ab, ns, n; const char *own, *show; const char *const *t; } DualEp;
static DualEp gD; static int gNum, gSe; /* the number and season most copies of this episode carry (the show info can differ from the releases) */
static void plain(const char *s, char *o, size_t cap) { size_t k = 0; for (; *s && k + 1 < cap; s++) { unsigned char c = (unsigned char)*s; if (isalnum(c) && c < 128) o[k++] = (char)tolower(c); else if (k && o[k-1] != ' ') o[k++] = ' '; } while (k && o[k-1] == ' ') k--; o[k] = 0; }
static int any_word(const char *l, const char *const *w) { for (; *w; w++) if (has_word(l, *w)) return 1; return 0; }
static int any_str(const char *l, const char *const *w) { for (; *w; w++) if (strstr(l, *w)) return 1; return 0; }
static void file_name(const char *path, char *l, size_t nl, char *f, size_t nf) { const char *b = strrchr(path, '/'); lower(b ? b + 1 : path, l, nl); char *d = strrchr(l, '.'); if (d && strlen(d) <= 5) *d = 0; plain(l, f, nf); }
/* does the file name carry number v as an episode number? (not a resolution, not "10 bit", a single digit only after "- " or "ep") */
static int has_num(const char *l, const char *f, int v) {
  if (v < 10) { char k[16]; snprintf(k, sizeof k, "- %d", v); const char *p = l; while ((p = strstr(p, k))) { p += strlen(k); if (!isalnum((unsigned char)*p) && *p != '.') return 1; } }
  for (const char *p = f; *p; p++) { if (!isdigit((unsigned char)*p) || (p > f && isdigit((unsigned char)p[-1]))) continue; const char *q = p; while (q > f && isalpha((unsigned char)q[-1])) q--; int pre = (int)(p - q);
    if (pre && q > f && q[-1] != ' ') continue;
    if (pre && !(pre == 1 && *q == 'e') && !(pre == 2 && !strncmp(q, "ep", 2)) && !(pre == 7 && !strncmp(q, "episode", 7))) continue;
    char *e; long n = strtol(p, &e, 10); if (n != v || (isalpha((unsigned char)*e) && !(*e == 'v' && isdigit((unsigned char)e[1]))) || !strncmp(e, " bit", 4)) continue;
    if (e - p >= 2 || pre || (p - f >= 8 && !strncmp(p - 8, "episode ", 8)) || (p - f >= 3 && !strncmp(p - 3, "ep ", 3)) || (p == f && e[0])) return 1; }
  return 0; }
/* "s03e05": both; "season 3", "3rd season", "s3": the season only (number -1); 0 = no season named */
static int file_season(const char *f, int *num) { int s = 0; *num = -1;
  for (const char *p = f; (p = strchr(p, 's')); p++) if (p == f || p[-1] == ' ') { if (sscanf(p, "s%2d e%4d", &s, num) == 2 || sscanf(p, "s%2dep%4d", &s, num) == 2 || sscanf(p, "s%2d ep%4d", &s, num) == 2) return s; *num = -1; }
  for (const char *p = f; *p; p++) if (isdigit((unsigned char)*p) && (p == f || p[-1] == ' ' || (p[-1] == 's' && (p - f < 2 || p[-2] == ' ')))) { char *e; long v = strtol(p, &e, 10); if (v < 30 && ((p - f >= 7 && !strncmp(p - 7, "season ", 7)) || (p > f && p[-1] == 's' && (!*e || *e == ' ')) || (isalpha((unsigned char)*e) && !strncmp(e + 2, " season", 7)))) return (int)v; p = e - 1; }
  return 0; }
/* the file's own name: 1-3 this episode (by season and number, by the show's running number, by the number alone), 0 can't tell, -1 another one, an extra or a sister series */
static int file_ep(const char *path) {
  char l[512], f[512]; file_name(path, l, sizeof l, f, sizeof f);
  static const char *const SIS[][2] = { {"ball gt","gt"},{"ballgt","gt"},{"ball kai","kai"},{"z kai","kai"},{"ball super","super"},{"ball z","ball z"},{"boruto","boruto"},{"shippuden","shippuden"},{"shippuuden","shippuden"},{"sennen kessen","thousand"},{"thousand year blood","thousand"},{"bakuen","explosion"},{"an explosion on","explosion"},{"oratoria","oratoria"},{"gun gale","gun gale"},{"vigilantes","vigilantes"},{"junior high","junior high"},{"four knights","four knights"},{"sac 2045","2045"},{"trust betrayal","trust"},{"super android","-"} };
  for (size_t i = 0; i < sizeof SIS / sizeof *SIS; i++) if (strstr(f, SIS[i][0]) && !strstr(gD.show, SIS[i][1]) && !strstr(gD.own, SIS[i][0])) return -1;
  if ((has_word(gD.show, "kai") && strstr(f, "ball") && !strstr(f, "kai")) || (has_word(gD.show, "gt") && strstr(f, "ball") && !strstr(f, "gt")) || (has_word(gD.show, "shippuden") && strstr(f, "naruto") && !strstr(f, "ship") && gNum < 221)) return -1;
  for (const char *p = l; *p; p++) { if (!isdigit((unsigned char)*p) || (p > l && isalnum((unsigned char)p[-1]))) continue; char *e; long v = strtol(p, &e, 10), w;
    if (*e == '\'' && !isalnum((unsigned char)e[1]) && v == gD.ep) return -1; /* 25' is the film's version of 25 */
    if (e - p >= 2 && *e == '-' && isdigit((unsigned char)e[1])) { char *g; w = strtol(e + 1, &g, 10); if (g - e >= 3 && !isalnum((unsigned char)*g) && w > v + 1 && w < v + 200 && ((v <= gNum && gNum <= w) || (v <= gD.ep && gD.ep <= w))) return -1; } /* many episodes in one file */
    p = e - 1; }
  if (strlen(gD.own) > 9 && strstr(f, gD.own) && !strstr(gD.show, gD.own)) return 1;
  static const char *const X[] = { "ova","ovas","oad","oav","special","specials","sp","theater","theatre","movie","film","ncop","nced","opening","ending","trailer","preview","pv","menu","bonus","extra","extras","recap","petit","mini","omake",NULL };
  int num, sea = file_season(f, &num), extra = strstr(f, " sp0") || strstr(f, " ova"); for (int i = 0; X[i]; i++) if (has_word(f, X[i]) && !has_word(gD.own, X[i])) extra = 1;
  if (num >= 0) return sea == gSe && num == gD.ep ? 1 : (num == gNum ? !extra && (sea == 1 || sea == gSe || gNum > 100) : has_num(l, f, gNum)) ? 2 : sea == gSe || (sea <= gD.ns && num == gD.ep) ? -1 : 0;
  if (extra) return -1;
  if (has_num(l, f, gNum)) return has_word(gD.show, "kai") && gD.se == 2 && gD.ep > 2 ? -1 : 2; /* (Kai's second season: the English release has 8 episodes more, the running numbers drift) */
  if (!has_num(l, f, gD.ep)) return 0;
  return sea && sea != gSe && (sea <= gD.ns || gSe != gD.se) ? -1 : 3; }
/* the words of the title in the file name: 1 this episode's, -1 clearly another one's, 0 none */
static int title_hit(const char *f, const char *t, int *len) { int hit = 0; *len = 0; while (*t) { char w[48]; int k = 0; while (*t && *t != ' ') { if (k < 47) w[k++] = *t; t++; } w[k] = 0; while (*t == ' ') t++; if (k > 2 && strcmp(w, "the") && strcmp(w, "and") && strcmp(w, "for") && !has_word(gD.show, w)) { (*len)++; hit += has_word(f, w); } } return hit; }
static int title_says(const char *path, const Stream *const *list, int cnt) { char l[512], f[512]; int n, h; file_name(path, l, sizeof l, f, sizeof f); h = title_hit(f, gD.own, &n); if (n && h * 2 >= n) return 1; int own = h, top = 0;
  for (int i = 0; i < gD.n; i++) { h = title_hit(f, gD.t[i], &n); if (h > top && strcmp(gD.t[i], gD.own)) top = h; int whole = strlen(gD.t[i]) > 9 && strstr(f, gD.t[i]) && !strstr(gD.show, gD.t[i]) && !strstr(gD.own, gD.t[i]); if (!whole && (h < 3 || h * 10 < n * 7 || h <= own + 1)) continue;
    if (whole) { int k = 0; for (int j = 0; j < cnt; j++) { char a[512], b[512]; file_name(list[j]->filename, a, sizeof a, b, sizeof b); k += strstr(b, gD.t[i]) != NULL; } if (k * 4 > cnt) continue; } /* (a season's name, "stone ocean", is a title too) */
    return -1; } return own >= 2 && own >= top; }
/* how good an English copy it is, 0 = not one */
static double dual_quality(const Stream *s, const BestRate *r) {
  char t[2048], l[2048]; best_stream_info(s, t, sizeof t); int res = res_n(best_res_of(t)), fe = file_ep(s->filename[0] ? s->filename : s->title); if (fe < 0) return 0;
  lower(t, l, sizeof l); if (strstr(l, "[up]")) return 0; blank(l, "._-[]()/&,+'`"); { char *g; while ((g = strstr(l, "\xe2\x80\x99"))) memset(g, ' ', 3); }
  static const char *const NO[] = { "dublado","animestotais","comando","bludv","legendado","abridged",NULL }, *const OTHER[] = { "latino","lat","castellano","hindi","tamil","telugu","vostfr","vfvostfr","truefrench","vf","ita",NULL }, *const CUT[] = { "one pace","ocean cut","cut to manga","director s cut","directors cut",NULL },
    *const PAIR[] = { "eng jap","eng jpn","jap eng","jpn eng","english japanese","japanese english","eng   jap","eng   jpn","jap   eng","jpn   eng","english   japanese","japanese   english","en ja ","ja en ","jp en ","en jp ","en de jp",NULL },
    *const MUL[] = { "multi audio","multy audio","multi dub","tri audio","triple audio",NULL }, *const DUB[] = { "english dub","eng dub","english audio","eng audio","engish audio",NULL },
    *const UP[] = { "upscale","upscaled","upscaling",NULL }, *const GOOD[] = { "aac","ac3","eac3","opus","aac2","opus2","ddp2","ddp5","dd2","dd5","dd","ddp",NULL }, *const ODD[] = { "flac","dts","truehd","pcm",NULL };
  if (any_word(l, NO) || any_str(l, CUT)) return 0;
  /* StremThru Torz and AIOStreams write the languages as symbols: 1 speaker = dual, loud speaker = multi, microphone + flags = the file's real sound tracks */
  static const char *const LAT[] = { "\xf0\x9f\x87\xae\xf0\x9f\x87\xb9","\xf0\x9f\x87\xaa\xf0\x9f\x87\xb8","\xf0\x9f\x87\xb5\xf0\x9f\x87\xb9","\xf0\x9f\x87\xa7\xf0\x9f\x87\xb7","\xf0\x9f\x87\xb2\xf0\x9f\x87\xbd",NULL }, *const EN[] = { "\xf0\x9f\x87\xac\xf0\x9f\x87\xa7","\xf0\x9f\x87\xba\xf0\x9f\x87\xb8",NULL };
  int sd = strstr(t,"\xf0\x9f\x94\x89") || strstr(t,"\xe1\xb4\x85\xe1\xb4\x9c\xe1\xb4\x8f"), sm = strstr(t,"\xf0\x9f\x8c\x90\x20\xf0\x9f\x94\x8a") != NULL, lat = any_str(t, LAT), en = any_str(t, EN), trk = 0; const char *mic = strstr(t,"\xf0\x9f\x8e\x99");
  if (mic) { char m[160]; int k = 0; mic += 4; if (!strncmp(mic, "\xef\xb8\x8f", 3)) mic += 3; while (k < 155 && (*mic == ' ' || !strncmp(mic, "\xf0\x9f\x87", 3))) m[k++] = *mic++, k += *mic && mic[-1] != ' ' ? (memcpy(m + k, mic, 3), mic += 3, 3) : 0; m[k] = 0; trk = any_str(m, EN) ? strstr(m,"\xf0\x9f\x87\xaf\xf0\x9f\x87\xb5") ? 3 : 2 : strstr(m,"\xf0\x9f\x87") ? 1 : 0; if (trk == 1) return 0; } /* 1 = no English track */
  if (trk < 2 && sd && lat && !en) return 0; /* Japanese + Italian, Spanish, Portuguese */
  { char nm[300]; lower(s->name, nm, sizeof nm); int ok = strstr(nm,"\xe2\x9a\xa1") != NULL; if ((!ok && strstr(nm,"[tb]") && strstr(nm,"torz")) || (!ok && strstr(nm,"(tb)") && !strstr(nm,"instant")) || strstr(nm,"\xf0\x9f\x8e\x9f") || strstr(l,"not ready")) return 0; } /* not on TorBox yet */
  { char *g; while ((g = strstr(l, "dubbed   multi audio"))) memset(g, ' ', 20); while ((g = strstr(l, "dubbed   multi subs   multi audio"))) memset(g, ' ', 33); while ((g = strstr(l, "multi sub"))) memset(g, ' ', 9); } /* ("multi subs" says nothing about the sound) (an addon's own tag, on French "MULTi" as well) */
  int enw = has_word(l,"eng") || has_word(l,"english") || has_word(l,"en"), gb = strstr(t,"\xf0\x9f\x87\xac\xf0\x9f\x87\xa7") != NULL, pair = any_str(l, PAIR), dual = strstr(l,"dual audio") || strstr(l,"dualaudio") || (has_word(l,"dual") && !strstr(gD.own,"dual")) || trk == 3 || (sd && !lat), multi = any_str(l, MUL) || (sm && en) || (sd && lat);
  if ((any_word(l, OTHER) || strstr(l,"pt br") || has_word(l,"ptbr") || strstr(l,"jp pt")) && !pair && !(multi && enw)) return 0; /* Japanese + Portuguese, Spanish, Italian... */
  double q = dual || pair ? 300 : multi && enw ? 290 : multi || (has_word(l,"multi") && gb && !strstr(t,"\xf0\x9f\x87\xab\xf0\x9f\x87\xb7")) ? 180 : any_str(l, DUB) ? 150 : 0; if (!q) return 0;
  if (!res && strstr(l,"remux") && !strstr(l,"dvd")) res = 1080;
  if (any_word(l, UP)) q -= 100; else if (res < 1080) q -= res >= 720 ? 150 : 190; /* below 1080p only when nothing better has English */
  if (r->need < (res >= 1080 ? 3 : 1)) q -= 60; if (!fe) q -= 170; { char p[2048]; int h, k; plain(t, p, sizeof p); h = 0; for (const char *w = gD.show; *w; ) { char o[48]; for (k = 0; *w && *w != ' '; w++) if (k < 47) o[k++] = *w; o[k] = 0; while (*w == ' ') w++; if (k > 2 && strcmp(o, "the") && strstr(p, o)) h = 1; } if (!h) q -= 150; } /* the show's name is nowhere: maybe another show */ if (!any_word(l, GOOD) && any_str(l, ODD)) q -= 45;
  q += (strstr(l,"remux") ? 30 : strstr(l,"bluray") || strstr(l,"blu ray") || strstr(l,"bdrip") || has_word(l,"bd") ? 24 : 12) + fmin(r->need, 14) * 2;
  return q > 1 ? q : fe && r->need >= 1 ? 1 : 0; }
static const Stream *pick_dual_first(const Stream *const *list, int n, double dur, const TvCaps *c, double mbps, BestRate *out) {
  double d = dur < 10 ? 24 : dur, qs[2048]; int all = n, direct = 0, doubt = -1, cnt[7] = {0}, sn[2] = {0}, num; BestRate r; if (n > 2048) n = 2048; /* (a show info that says "1 min") */
  for (int i = 0; i < n; i++) { char l[512], f[512]; if (!list[i]->p2p && best_rate(list[i], c, mbps, d, &r) && !r.nodec) direct = 1; file_name(list[i]->filename, l, sizeof l, f, sizeof f);
    for (int k = 0; k < 7; k++) if (gD.ab + k > 3 && has_num(l, f, gD.ab + k - 3)) cnt[k]++;
    int s = file_season(f, &num); if ((s == gD.se || s == gD.se + 1) && (num >= 0 ? num == gD.ep : has_num(l, f, gD.ep))) sn[s - gD.se]++; }
  gNum = gD.ab; if (gD.ab != gD.ep) for (int k = 0, m = cnt[3] > 2 ? cnt[3] : 2; k < 7; k++) if (cnt[k] > m) { m = cnt[k]; gNum = gD.ab + k - 3; }
  gSe = gD.se + (sn[1] > 2 && sn[1] * 10 >= sn[0] * 6);
  for (int i = 0; i < n; i++) { qs[i] = 0; if (!list[i]->url[0] || (direct && list[i]->p2p)) continue; if (!best_rate(list[i], c, mbps, d, &r) || r.nodec || r.need * (list[i]->p2p ? 1.6 : 1.15) > r.cap) continue;
    qs[i] = dual_quality(list[i], &r); }
  for (;;) { int b = -1; for (int i = 0; i < n; i++) if (qs[i] > 0 && (b < 0 || qs[i] > qs[b])) b = i;
    if (b < 0 && doubt < 0) return best_pick(list, all, dur, c, mbps, out); if (b < 0) { if (out) best_rate(list[doubt], c, mbps, d, out); return list[doubt]; }
    int v = title_says(list[b]->filename, list, n), self = v, kind = file_ep(list[b]->filename), no = v < 0, yes = v > 0, same = 1;
    if (!v && kind > 0) for (int i = 0; i < n; i++) if (file_ep(list[i]->filename) == kind) { same++; v = title_says(list[i]->filename, list, n); no += v < 0; yes += v > 0; } /* files with the same number that name an episode */
    if (no > yes && no * 4 >= same) { qs[b] = 0; if (!self && kind == 1 && doubt < 0) doubt = b; continue; }
    if (out) best_rate(list[b], c, mbps, d, out); return list[b]; } }
/* animation made in Japan first of all (a western show drawn there is not) */
static int is_anime(const cJSON *meta) {
  static const char *const W[] = { "united states","usa","united kingdom","uk","canada","france","australia","ireland","germany","spain","italy","belgium","denmark",NULL };
  const cJSON *g, *co = cJSON_GetObjectItemCaseSensitive(meta, "country"); int an = 0; char l[256], *p = l;
  cJSON_ArrayForEach(g, cJSON_GetObjectItemCaseSensitive(meta, "genres")) if (cJSON_IsString(g)) { lower(g->valuestring, l, sizeof l); an |= !strcmp(l, "animation"); }
  if (!an || !cJSON_IsString(co)) return 0;
  for (lower(co->valuestring, l, sizeof l); p; ) { char *e = strchr(p, ','), w[256]; if (e) *e++ = 0; plain(p, w, sizeof w); if (!strcmp(w, "japan")) return 1; for (int i = 0; W[i]; i++) if (!strcmp(w, W[i])) return 0; p = e; }
  return 0; }
static int ep_of(const cJSON *v, int *ep) { const cJSON *s = cJSON_GetObjectItemCaseSensitive(v, "season"), *e = cJSON_GetObjectItemCaseSensitive(v, "episode"); if (!cJSON_IsNumber(e) || !e->valueint) e = cJSON_GetObjectItemCaseSensitive(v, "number"); *ep = cJSON_IsNumber(e) ? e->valueint : 0; return cJSON_IsNumber(s) ? s->valueint : 0; }
static const char *ep_title(const cJSON *v) { const cJSON *t = cJSON_GetObjectItemCaseSensitive(v, "name"); if (!cJSON_IsString(t) || !t->valuestring[0]) t = cJSON_GetObjectItemCaseSensitive(v, "title"); return cJSON_IsString(t) ? t->valuestring : ""; }
const Stream *best_pick_ep(const Stream *const *list, int n, double durMin, const TvCaps *c, double mbps, BestRate *out, const cJSON *meta, const char *vid) {
  const cJSON *vs = cJSON_GetObjectItemCaseSensitive(meta, "videos"), *me = NULL, *nm = cJSON_GetObjectItemCaseSensitive(meta, "name"), *v; int se = 0, ep = 0, s, e, seen = 0;
  if (n > 0 && vid && !strcmp(prefAudio, "eng") && cJSON_IsString(nm) && is_anime(meta)) cJSON_ArrayForEach(v, vs) { const cJSON *id = cJSON_GetObjectItemCaseSensitive(v, "id"); if (cJSON_IsString(id) && !strcmp(id->valuestring, vid)) { me = v; se = ep_of(v, &ep); break; } }
  size_t need = 0; int nt = cJSON_GetArraySize(vs); if (me) cJSON_ArrayForEach(v, vs) need += strlen(ep_title(v)) + 1;
  char *buf = me && se > 0 && ep > 0 ? malloc(need + 1) : NULL, *p = buf, show[256]; const char **t = buf ? malloc(nt * sizeof *t) : NULL;
  if (!t) { free(buf); return best_pick(list, n, durMin, c, mbps, out); }
  gD = (DualEp){ .se = se, .ep = ep, .ab = 1, .ns = 1, .own = "", .show = show, .t = t }; plain(nm->valuestring, show, sizeof show);
  cJSON_ArrayForEach(v, vs) { if ((s = ep_of(v, &e)) <= 0) continue; if (v == me) seen = 1; else if (s < se || (s == se && (e < ep || (e == ep && !seen)))) gD.ab++; if (s > gD.ns) gD.ns = s;
    const char *q = ep_title(v); size_t k = strlen(q) + 1; plain(q, p, k); t[gD.n++] = p; if (v == me) gD.own = p; p += k; }
  const Stream *b = pick_dual_first(list, n, durMin, c, mbps, out); memset(&gD, 0, sizeof gD); free(t); free(buf); return b; }

#ifdef SB_BEST_PURE
int best_dts_mode(void) { return 0; } /* the scoring test: Auto, as the web app scores */
#endif
#ifndef SB_BEST_PURE
int best_on(void) { return !strcmp(store_get("autoBest", "false"), "true"); }
int best_dur(const cJSON *meta, const char *type) {
  const cJSON *rt = meta ? cJSON_GetObjectItemCaseSensitive(meta, "runtime") : NULL; char b[64] = "";
  if (cJSON_IsString(rt) && rt->valuestring) snprintf(b, sizeof b, "%s", rt->valuestring); else if (cJSON_IsNumber(rt)) snprintf(b, sizeof b, "%g", rt->valuedouble);
  int d = sb_runtime_min(b); if (d) return d;
  { const char *id = js_str(meta, "id", ""); int anime = !strncmp(id, "kitsu:", 6) || !strncmp(id, "mal:", 4) || !strncmp(id, "anilist:", 8); const cJSON *g; cJSON_ArrayForEach(g, js_arr(meta, "genres")) if (cJSON_IsString(g) && (!strcasecmp(g->valuestring, "anime") || !strcasecmp(g->valuestring, "animation"))) anime = anime || (type && !strcmp(type, "series"));
    if (anime) return type && !strcmp(type, "series") ? 24 : 100; } /* (an anime episode: 24 min, not 45: its bitrate was taken for half what it is) */
  return type && !strcmp(type, "series") ? 45 : 110;
}

/* ---- worker results, handed to the main thread ------------------------------------------------------ */
static pthread_mutex_t mailMu = PTHREAD_MUTEX_INITIALIZER;
static struct { int capsReady, capsSure, dtsCfg, speedReady, speedOk; TvCaps caps; double mbps; } mail;

/* ---- what the TV can show and decode ---------------------------------------------------------------- */
static TvCaps caps; static int capsKnown = -1, capsAsking;
typedef struct { void (*cb)(const TvCaps *, void *); void *ud; } CapsWait;
static CapsWait capsWaits[8]; static int nCapsWaits;
const TvCaps *best_caps(void) {
  if (capsKnown < 0) { const cJSON *n = store_node("tvCaps2"); capsKnown = 0;
    if (cJSON_IsObject(n) && cJSON_GetObjectItemCaseSensitive(n, "maxRes")) { caps.maxRes = (int)js_num(n, "maxRes", 1080); caps.hdr = js_bool(n, "hdr", 0); caps.dv = js_bool(n, "dv", 0); caps.av1 = js_bool(n, "av1", 0); caps.truehd = js_bool(n, "truehd", 0); capsKnown = 1;
      caps.dts = best_learned("dts") == 1 || (best_learned("dts") < 0 && js_bool(n, "dtsCfg", 0));
      /* what playback taught: a format this TV refused twice counts as one it can't play */
      if (best_fmt_avoided(FMT_AV1)) caps.av1 = 0; if (best_fmt_avoided(FMT_DV)) caps.dv = 0; if (best_fmt_avoided(FMT_HDR)) caps.hdr = 0; if (best_fmt_avoided(FMT_4K) && caps.maxRes > 1080) caps.maxRes = 1080; } } /* the old "dts" (a guess from the webOS release) no longer counts */ /* the old "dts" (a guess from the webOS release) no longer counts */
  if (capsKnown > 0 && caps.dts && best_tv_lacks_dts()) caps.dts = 0; /* (#43: the year known after the caps were read) */
  return capsKnown > 0 ? &caps : NULL;
}
/* the learned flags sit beside the asked ones in tvCaps2 ("dtsLearned", "hlsHevcOk", "dv81Hls", "dv5Hls"): kept when the caps are asked again */
static const char *learned_key(const char *what) { return !strcmp(what, "dts") ? "dtsLearned" : what; }
/* Settings > Audio > DTS sound: "auto" (playback finds out), "convert" (always converted), "off" (the TV plays it) */
int best_dts_mode(void) { const char *m = store_get("dtsMode", "auto"); return !strcmp(m, "convert") ? 1 : !strcmp(m, "off") ? 2 : 0; }
/* once, from this version: what the local stream taught before is forgotten (a failed restart there could end the next
   attempt too), so each TV tries the converted stream again; what the TV taught about DTS stays */
static void learned_reset_once(void) {
  static int done; if (done) return; done = 1;
  if (!strcmp(store_get("learnedReset", ""), "3")) return; /* (3: 1.1.2 forgets again, as a slow torrent could have taught "no" before) */
  const cJSON *o = store_node("tvCaps2");
  if (cJSON_IsObject(o) && (cJSON_GetObjectItemCaseSensitive(o, "hlsHevcOk") || cJSON_GetObjectItemCaseSensitive(o, "dv81Hls"))) {
    cJSON *n = cJSON_Duplicate(o, 1);
    if (n) { cJSON_DeleteItemFromObjectCaseSensitive(n, "hlsHevcOk"); cJSON_DeleteItemFromObjectCaseSensitive(n, "dv81Hls"); store_set_node("tvCaps2", n); fprintf(stderr, "[best] the local stream's lessons forgotten once: tried again\n"); } }
  store_set("learnedReset", "3");
}
int best_learned(const char *what) {
  learned_reset_once();
  const cJSON *v = cJSON_GetObjectItemCaseSensitive(store_node("tvCaps2"), learned_key(what));
  return cJSON_IsBool(v) ? cJSON_IsTrue(v) : -1;
}
void best_learn(const char *what, int yes) {
  if (best_learned(what) == !!yes) return;
  const cJSON *o = store_node("tvCaps2"); cJSON *n = cJSON_IsObject(o) ? cJSON_Duplicate(o, 1) : cJSON_CreateObject(); if (!n) return;
  cJSON_DeleteItemFromObjectCaseSensitive(n, learned_key(what)); cJSON_AddBoolToObject(n, learned_key(what), yes != 0); store_set_node("tvCaps2", n);
  if (!strcmp(what, "dts") && capsKnown > 0) caps.dts = yes != 0;
  fprintf(stderr, "[best] learned: %s %s\n", what, yes ? "yes" : "no"); best_ctx();
}
/* the TV for the reports ("[ctx] tv ..."): what it can play as probed (maxRes, HDR, Dolby Vision, AV1, TrueHD) and what
   playback taught (DTS, the local stream's HEVC, Dolby Vision through HLS...), with the settings that steer them */
static pthread_mutex_t cfgMu = PTHREAD_MUTEX_INITIALIZER; static char cfgSound[300] = "?", cfgPic[300] = "?"; /* (the TV's model configs on sound and picture; "?" where the platform has none to say) */
void best_tv_configs(char *snd, size_t sc, char *pic, size_t pc) { pthread_mutex_lock(&cfgMu); if (snd) snprintf(snd, sc, "%s", cfgSound); if (pic) snprintf(pic, pc, "%s", cfgPic); pthread_mutex_unlock(&cfgMu); }
void best_ctx(void) { extern void crashrep_ctx(const char *topic, const char *fmt, ...); extern void crashrep_ctx_soft(const char *topic, const char *fmt, ...); extern int best_tv_lacks_dts(void);
  /* always every field, "?" while not known (the owner: every report carries Dolby Vision, DTS and the rest) */
  const TvCaps *c = best_caps(); const char *yn[3] = { "?", "no", "yes" }; TvCaps st;
  if (!c) { const cJSON *o = store_node("tvCaps2"), *m = cJSON_GetObjectItemCaseSensitive(o, "maxRes"); /* (not asked this run yet: what the last probe kept) */
    if (cJSON_IsNumber(m)) { memset(&st, 0, sizeof st); st.maxRes = (int)m->valuedouble; st.hdr = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, "hdr")); st.dv = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, "dv"));
      st.av1 = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, "av1")); st.truehd = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(o, "truehd")); c = &st; } }
  #define YN(k) yn[best_learned(k) + 1]
  char mr[12] = "?"; if (c && c->maxRes > 0) snprintf(mr, sizeof mr, "%d", c->maxRes);
  int dl = best_learned("dts"); const char *dts = dl == 1 ? "plays" : dl == 0 || best_tv_lacks_dts() ? "converted" : "untested";
  crashrep_ctx("tv", "maxRes=%s hdr=%s dv=%s dts=%s truehd=%s av1=%s | dv lessons: 8.1 in HLS %s, 5 in HLS %s, HEVC in HLS %s | dtsMode=%s dv7Convert=%s",
    mr, c ? (c->hdr ? "yes" : "no") : "?", c ? (c->dv ? "yes" : "no") : "?", dts, c ? (c->truehd ? "yes" : "no") : "?", c ? (c->av1 ? "yes" : "no") : "?",
    YN("dv81Hls"), YN("dv5Hls"), YN("hlsHevcOk"), store_get("dtsMode", "auto"), store_get("dv7Convert", "true"));
  { char snd[300], pic[300]; best_tv_configs(snd, sizeof snd, pic, sizeof pic);
    if (!strcmp(snd, "?")) snprintf(snd, sizeof snd, "%.290s", store_get("tvCfgSound", "?")); if (!strcmp(pic, "?")) snprintf(pic, sizeof pic, "%.290s", store_get("tvCfgPic", "?")); /* (kept from the last probe) */
    crashrep_ctx("sink", "the TV's own configs: %s", snd); crashrep_ctx_soft("picture", "the TV's own configs: %.150s \xc2\xb7 no film yet", pic); } /* (sound: DTS, passthrough, ARC/eARC, Atmos... as the TV lists them) */
  #undef YN
}
/* a luna answer read the web's way: anything set and not false counts */
static int truthy(const cJSON *v) { return cJSON_IsTrue(v) || (cJSON_IsNumber(v) && v->valuedouble != 0) || (cJSON_IsString(v) && v->valuestring && *v->valuestring) || cJSON_IsObject(v) || cJSON_IsArray(v); }
__attribute__((weak)) int plat_tv_year(void) { return 0; } /* (a platform that can't say: 0, unknown) */
static int webos_major(void);
/* #43: LG dropped DTS again in 2025, and those sets play a DTS film's picture with no error (Auto learned "this TV plays
   DTS" from 3 s of silent play, and never converted again). Only where it is sure: webOS 25 or later (release 10+), the
   model's own year 2025 or later (an older set given webOS 25 keeps what it does today), and no config key saying DTS */
int best_tv_lacks_dts(void) { if (webos_major() < 10 || plat_tv_year() < 2025) return 0; const cJSON *n = store_node("tvCaps2"); return !js_bool(n, "dtsCfg", 0); }
static int webos_major(void) { const char *d = plat_device_name(), *p = d ? strstr(d, "webOS ") : NULL; return p ? atoi(p + 6) : 0; }
#ifdef SB_TPK
/* Samsung: no service of the TV tells its panel; its model name does, by Samsung's own naming (UE55AU7175: region and
   kind, size, series letters, series number). Q/QN/QE/GQ (QLED), S (OLED) and LS (Frame, Serif) series and series
   numbers from 6 up are UHD panels; 4 and 5 are HD and Full HD. Every Samsung UHD set from 2017 on shows HDR10, none
   shows Dolby Vision. 1 UHD, 0 HD/Full HD, -1 a name that does not read this way (then as before: 1080p, no HDR) */
static int samsung_uhd(const char *m) {
  if (!m || !m[0]) return -1;
  size_t i = 0; char pre[4] = ""; int k = 0;
  while (m[i] >= 'A' && m[i] <= 'Z' && k < 3) pre[k++] = m[i++]; pre[k] = 0;
  if (k < 2 || m[i] < '0' || m[i] > '9') return -1;
  while (m[i] >= '0' && m[i] <= '9') i++;                         /* the size */
  char ser[4] = ""; k = 0; while (m[i] >= 'A' && m[i] <= 'Z' && k < 3) ser[k++] = m[i++]; ser[k] = 0;
  if (!k || m[i] < '0' || m[i] > '9') return -1;
  if (pre[0] == 'Q' || (pre[0] == 'G' && pre[1] == 'Q') || ser[0] == 'Q' || ser[0] == 'S' || (ser[0] == 'L' && ser[1] == 'S')) return 1;
  return m[i] >= '6' ? 1 : 0;
}
#endif
static void *caps_worker(void *arg) {
  (void)arg; TvCaps c = FALLBACK;
#ifdef SB_TPK
  { const char *model = sbh_tv_model(); int u = samsung_uhd(model);
    if (u >= 0) { c.maxRes = u ? 2160 : 1080; c.hdr = u; } /* (DV, AV1, DTS, TrueHD: no, every doubt a no) */
    fprintf(stderr, "[best] Samsung %s: %s\n", model[0] ? model : "(no model name)", u < 0 ? "a name this rule does not read: 1080p, no HDR" : u ? "a UHD panel with HDR10, by its name" : "an HD or Full HD panel, by its name");
    const char *ov = getenv("SB_TVCAPS"); if (ov) { int x; const char *p; if ((p = strstr(ov, "maxRes=")) && sscanf(p + 7, "%d", &x) == 1) c.maxRes = x; if ((p = strstr(ov, "hdr=")) && sscanf(p + 4, "%d", &x) == 1) c.hdr = x; }
    fprintf(stderr, "[best] TV: %dp, HDR %d, Dolby Vision %d, AV1 %d, DTS %d, TrueHD %d\n", c.maxRes, c.hdr, c.dv, c.av1, c.dts, c.truehd);
    pthread_mutex_lock(&mailMu); mail.caps = c; mail.capsSure = u >= 0; mail.dtsCfg = -1; mail.capsReady = 1; pthread_mutex_unlock(&mailMu);
    return NULL; }
#endif
  char *r = plat_luna_call("luna://com.webos.service.tv.systemproperty/getSystemInfo", "{\"keys\":[\"UHD\"]}", 3000);
  cJSON *j = r ? cJSON_Parse(r) : NULL; free(r); const cJSON *u = cJSON_GetObjectItemCaseSensitive(j, "UHD");
  if (cJSON_IsTrue(u) || (cJSON_IsString(u) && !strcmp(u->valuestring, "true"))) c.maxRes = 2160;
  int sure = u != NULL; cJSON_Delete(j);
  if (!sure) { int lines = plat_panel_lines(); if (lines >= 2160) c.maxRes = 2160; /* the service refused or kept quiet: the panel as SDL sees it */
    fprintf(stderr, "[best] no answer on the panel from the TV: %d lines from SDL; asked again next start\n", lines); }
  r = plat_luna_call("luna://com.webos.service.config/getConfigs", "{\"configNames\":[\"tv.model.supportHDR\",\"tv.model.supportDolbyVisionHDR\"]}", 3000);
  j = r ? cJSON_Parse(r) : NULL; free(r); const cJSON *k = cJSON_GetObjectItemCaseSensitive(j, "configs");
  c.hdr = truthy(cJSON_GetObjectItemCaseSensitive(k, "tv.model.supportHDR")); c.dv = truthy(cJSON_GetObjectItemCaseSensitive(k, "tv.model.supportDolbyVisionHDR")); cJSON_Delete(j);
  /* The codecs: the TV's media engine has no query for them (the web asked its browser's canPlayType):
     - DTS: LG decoded it up to the 2019 sets, dropped it in 2020-2022, brought it back on some 2023/24 models only
       and dropped it again in 2025, so the release says nothing. A config key naming DTS is taken where the
       firmware has one (dtsCfg); what playback shows (best_learn) wins over it, and the player tries the TV's own
       decoder while nothing is known.
     - AV1: decoded from the 2020 sets on (webOS 5+), the 4K panels at least; earlier sets have no AV1 at all.
     - TrueHD: these TVs only pass it through to an eARC receiver and are silent without one: never counted.
     A wrong "no" only costs a little score; a wrong "yes" would pick a stream that plays without sound or
     picture, so every doubt is a no. */
  int v = webos_major(), dtsCfg = -1;
  c.dts = 0; c.av1 = v >= 6 || (v == 5 && c.maxRes == 2160); c.truehd = 0;
  r = plat_luna_call("luna://com.webos.service.config/getConfigs", "{\"configNames\":[\"tv.model.*\"]}", 3000);
  j = r ? cJSON_Parse(r) : NULL; free(r); k = cJSON_GetObjectItemCaseSensitive(j, "configs");
  { /* the TV's own word on its sound and picture (its model configs, as they are: never a guess), for the reports */
    char a[300] = "", pi[300] = ""; size_t al = 0, pl = 0; const cJSON *e;
    if (cJSON_IsObject(k)) cJSON_ArrayForEach(e, k) { if (!e->string || !(cJSON_IsBool(e) || cJSON_IsNumber(e) || cJSON_IsString(e))) continue;
      char lk[96]; size_t q = 0; for (; e->string[q] && q + 1 < sizeof lk; q++) lk[q] = (char)(e->string[q] >= 'A' && e->string[q] <= 'Z' ? e->string[q] + 32 : e->string[q]); lk[q] = 0;
      const char *nm = e->string; if (!strncmp(nm, "tv.model.", 9)) nm += 9; if (!strncmp(nm, "support", 7) && nm[7]) nm += 7; /* (tv.model.supportDTS: "DTS") */
      char v[24]; if (cJSON_IsBool(e)) snprintf(v, sizeof v, "%s", cJSON_IsTrue(e) ? "yes" : "no"); else if (cJSON_IsNumber(e)) snprintf(v, sizeof v, "%g", e->valuedouble); else snprintf(v, sizeof v, "%.20s", e->valuestring);
      int snd = strstr(lk, "dts") || strstr(lk, "dolbyaudio") || strstr(lk, "atmos") || strstr(lk, "arc") || strstr(lk, "spdif") || strstr(lk, "passthrough") || strstr(lk, "ac4") || strstr(lk, "truehd") || strstr(lk, "soundbar") || strstr(lk, "optical") || strstr(lk, "ddp");
      int pic = !snd && (strstr(lk, "dolbyvision") || strstr(lk, "hdr") || strstr(lk, "hlg") || strstr(lk, "dovi") || strstr(lk, "technicolor"));
      char *b = snd ? a : pic ? pi : NULL; size_t *bl = snd ? &al : &pl; if (!b) continue;
      int w = snprintf(b + *bl, 300 - *bl, "%s%s=%s", *bl ? " " : "", nm, v); if (w > 0 && *bl + (size_t)w < 300) *bl += (size_t)w; else b[*bl] = 0; }
    pthread_mutex_lock(&cfgMu); snprintf(cfgSound, sizeof cfgSound, "%s", cJSON_IsObject(k) ? (al ? a : "none listed") : "?"); snprintf(cfgPic, sizeof cfgPic, "%s", cJSON_IsObject(k) ? (pl ? pi : "none listed") : "?"); pthread_mutex_unlock(&cfgMu); }
  if (cJSON_IsObject(k)) { const cJSON *e; cJSON_ArrayForEach(e, k) { if (!e->string || !cJSON_IsBool(e)) continue; /* tv.model.supportDTS and the like, on firmware that has one */
      char lk[96]; size_t q = 0; for (; e->string[q] && q + 1 < sizeof lk; q++) lk[q] = (char)(e->string[q] >= 'A' && e->string[q] <= 'Z' ? e->string[q] + 32 : e->string[q]); lk[q] = 0;
      if (strstr(lk, "dts") && !strstr(lk, "pass") && !strstr(lk, "spdif")) { dtsCfg = cJSON_IsTrue(e); fprintf(stderr, "[best] the TV's config: %s %s\n", e->string, dtsCfg ? "true" : "false"); } } }
  cJSON_Delete(j);
  c.dts = dtsCfg == 1; /* what playback learned is applied on the main thread (caps_landed) */
  const char *ov = getenv("SB_TVCAPS"); /* testing: SB_TVCAPS="maxRes=2160,hdr=1,dv=1,av1=0,dts=1,truehd=0" */
  if (ov) { int x; const char *p;
    if ((p = strstr(ov, "maxRes=")) && sscanf(p + 7, "%d", &x) == 1) c.maxRes = x; if ((p = strstr(ov, "hdr=")) && sscanf(p + 4, "%d", &x) == 1) c.hdr = x; if ((p = strstr(ov, "dv=")) && sscanf(p + 3, "%d", &x) == 1) c.dv = x;
    if ((p = strstr(ov, "av1=")) && sscanf(p + 4, "%d", &x) == 1) c.av1 = x; if ((p = strstr(ov, "dts=")) && sscanf(p + 4, "%d", &x) == 1) c.dts = x; if ((p = strstr(ov, "truehd=")) && sscanf(p + 7, "%d", &x) == 1) c.truehd = x; }
  fprintf(stderr, "[best] TV: %dp, HDR %d, Dolby Vision %d, AV1 %d, DTS %d, TrueHD %d (webOS %d)\n", c.maxRes, c.hdr, c.dv, c.av1, c.dts, c.truehd, v);
  pthread_mutex_lock(&mailMu); mail.caps = c; mail.capsSure = sure; mail.dtsCfg = dtsCfg; mail.capsReady = 1; pthread_mutex_unlock(&mailMu);
  return NULL;
}
void best_caps_probe(void (*cb)(const TvCaps *c, void *ud), void *ud) {
  if (best_caps()) { if (cb) cb(&caps, ud); return; }
  if (cb && nCapsWaits < 8) { capsWaits[nCapsWaits].cb = cb; capsWaits[nCapsWaits].ud = ud; nCapsWaits++; }
  if (capsAsking) return;
  (void)plat_tv_year(); /* (#43: the model asked now, on this thread, so its year is known before the first film) */
  capsAsking = 1; pthread_t t; if (pthread_create(&t, NULL, caps_worker, NULL)) { capsAsking = 0; caps_worker(NULL); return; } pthread_detach(t);
}
static void caps_landed(const TvCaps *c, int sure, int dtsCfg) {
  caps = *c; capsKnown = 1; capsAsking = 0;
  { char snd[300], pic[300]; best_tv_configs(snd, sizeof snd, pic, sizeof pic); if (strcmp(snd, "?")) store_set("tvCfgSound", snd); if (strcmp(pic, "?")) store_set("tvCfgPic", pic); } /* (the reports' sink and picture lines, the next starts too) */
  if (best_learned("dts") >= 0) caps.dts = best_learned("dts"); /* learned while the worker asked */
  if (sure) { /* kept only when the TV answered: a guess serves this run only */
  cJSON *n = cJSON_CreateObject(); cJSON_AddNumberToObject(n, "maxRes", c->maxRes); cJSON_AddBoolToObject(n, "hdr", c->hdr); cJSON_AddBoolToObject(n, "dv", c->dv);
  cJSON_AddBoolToObject(n, "av1", c->av1); cJSON_AddBoolToObject(n, "truehd", c->truehd); if (dtsCfg >= 0) cJSON_AddBoolToObject(n, "dtsCfg", dtsCfg);
  static const char *const KEEP[] = { "dtsLearned", "hlsHevcOk", "dv81Hls", "dv5Hls" }; /* what playback taught stays */
  for (int i = 0; i < 4; i++) { int v = best_learned(KEEP[i]); if (v >= 0) cJSON_AddBoolToObject(n, KEEP[i], v); }
  { const cJSON *o = store_node("tvCaps2"); static const char *const RK[] = { "refAv1", "refHevc10", "refDv", "ref4k", "refHdr" }; for (int i = 0; i < 5; i++) { double v = js_num(o, RK[i], 0); if (v > 0) cJSON_AddNumberToObject(n, RK[i], v); } } /* (and the refusals counted) */
  store_set_node("tvCaps2", n); }
  best_ctx();
  int nw = nCapsWaits; CapsWait w[8]; memcpy(w, capsWaits, sizeof w); nCapsWaits = 0;
  for (int i = 0; i < nw; i++) w[i].cb(&caps, w[i].ud);
}

/* ---- the line: six downloads at once for 7 s, the first second left out (connections still opening) ---------- */
/* Cloudflare's test server answers 429 to a download of 10 MB or more (since 2026-11; 50 MB was asked before and
   every answer was refused): pieces under that, one after another, and six at once so the moment between two pieces
   (a new connection) is covered by the others; a refusal halves the piece (down to 1 MB) in case the limit moves
   again, and a worker refused four times stops instead of asking on. Only a 2xx answer's bytes count. A line well
   past what streams need (some hundreds of Mbps) may read a little low from those new connections; no pick changes. */
#define SPEED_BASE "https://speed.cloudflare.com/__down?bytes="
#define SPEED_PIECE 9500000
#define SPEED_WORKERS 6
#define WARM_MS 1000
#define END_MS 7000
static struct { volatile int stop; Uint32 t0; long long bytes; pthread_mutex_t mu; volatile int piece, refused; } SP = { 0, 0, 0, PTHREAD_MUTEX_INITIALIZER, SPEED_PIECE, 0 };
static int speedBusy; static double speedAt; static void (*speedCb)(int, double, void *); static void *speedUd; static volatile int speedDropped;
typedef struct { long long got; } SpeedRun; /* one piece's bytes, taken back if it did not answer 2xx */
static int speed_sink(const unsigned char *p, size_t n, void *ud) {
  (void)p; Uint32 el = SDL_GetTicks() - SP.t0;
  if (SP.stop || el >= END_MS) return 0;
  if (n && el >= WARM_MS) { ((SpeedRun *)ud)->got += (long long)n; pthread_mutex_lock(&SP.mu); SP.bytes += (long long)n; pthread_mutex_unlock(&SP.mu); } /* (live, for the number shown meanwhile) */
  return 1;
}
static void *speed_one(void *arg) {
  (void)arg; int refused = 0;
  for (;;) { Uint32 el = SDL_GetTicks() - SP.t0; if (SP.stop || el >= END_MS) break;
    char url[96]; snprintf(url, sizeof url, SPEED_BASE "%d", SP.piece); SpeedRun r = { 0 };
    int st = net_stream_sync(url, (int)(END_MS - el) + 300, speed_sink, &r);
    if (st >= 300) { pthread_mutex_lock(&SP.mu); SP.bytes -= r.got; pthread_mutex_unlock(&SP.mu); } /* an answer that is not a 2xx: its bytes (an error page) taken back (stopped at the end or cut off: real bytes, kept) */
    if (st >= 400) { if (SP.piece > 1000000) SP.piece /= 2; SP.refused = st; if (++refused >= 4) break; SDL_Delay(150); } /* refused: a smaller piece */
    el = SDL_GetTicks() - SP.t0; if (st == 0 || st == -1 || SP.stop || el >= END_MS - 300) break; } /* a piece done early: the next */
  return NULL;
}
static void *speed_boss(void *arg) {
  (void)arg; pthread_t w[SPEED_WORKERS]; int nw = 0;
  for (int i = 0; i < SPEED_WORKERS; i++) if (!pthread_create(&w[nw], NULL, speed_one, NULL)) nw++;
  while (!SP.stop && SDL_GetTicks() - SP.t0 < END_MS) SDL_Delay(20);
  Uint32 now = SDL_GetTicks(); SP.stop = 1;
  for (int i = 0; i < nw; i++) pthread_join(w[i], NULL);
  double secs = fmax(0.5, ((double)((now - SP.t0) < END_MS ? (now - SP.t0) : END_MS) - WARM_MS) / 1000), mbps = floor(SP.bytes * 8 / secs / 1e5 + 0.5) / 10;
  fprintf(stderr, "[best] speed: %.1f Mbps (%lld bytes in %.1f s, pieces of %.1f MB)%s%s\n", mbps, SP.bytes, secs, SP.piece / 1e6, speedDropped ? ", cancelled" : "", SP.refused ? ", the test server refused some" : "");
  if (SP.refused) fprintf(stderr, "[best] speed: the test server answered %d\n", SP.refused);
  pthread_mutex_lock(&mailMu); mail.speedOk = SP.bytes > 0 && mbps > 0; mail.mbps = mbps; mail.speedReady = 1; pthread_mutex_unlock(&mailMu);
  return NULL;
}
double best_speed_live(void) { /* the speed so far, once the first second has passed */
  if (!speedBusy) return 0; Uint32 el = SDL_GetTicks() - SP.t0; if (el < WARM_MS + 400) return 0; if (el > END_MS) el = END_MS;
  pthread_mutex_lock(&SP.mu); long long by = SP.bytes; pthread_mutex_unlock(&SP.mu); return by * 8.0 / ((el - WARM_MS) / 1000.0) / 1e6; }
double best_net_mbps(void) { return atof(store_get("netMbps", "0")); }
int best_speed_busy(void) { return speedBusy; }
double best_speed_since(void) { return speedBusy ? app_now() - speedAt : -1; }
void best_speed_run(void (*cb)(int, double, void *), void *ud) {
  if (speedBusy) return;
  speedBusy = 1; speedAt = app_now(); speedCb = cb; speedUd = ud; speedDropped = 0;
  SP.stop = 0; SP.bytes = 0; SP.piece = SPEED_PIECE; SP.refused = 0; SP.t0 = SDL_GetTicks();
  pthread_t t; if (pthread_create(&t, NULL, speed_boss, NULL)) { speedBusy = 0; if (cb) cb(0, 0, ud); return; } pthread_detach(t);
}
void best_speed_cancel(void) { if (!speedBusy) return; speedDropped = 1; SP.stop = 1; }
static void speed_landed(int ok, double mbps) {
  speedBusy = 0; if (speedDropped) return;
  if (ok) { char b[32]; snprintf(b, sizeof b, "%.1f", mbps); size_t n = strlen(b); if (n > 2 && !strcmp(b + n - 2, ".0")) b[n - 2] = 0; store_set("netMbps", b);
    snprintf(b, sizeof b, "%.0f", (double)time(NULL) * 1000); store_set("netAt", b); }
  if (speedCb) speedCb(ok, mbps, speedUd);
}

/* ---- choosing for Play ------------------------------------------------------------------------------- */
/* The player's title art comes up at once and stays while the addons answer. All answered: chosen at once; some
   still answering: up to 10 s for them all (most answer in 1-3 s), then the best of what came; with nothing usable
   by then, the first usable one that comes, up to 30 s. One quiet line says what it waits for. */
static unsigned long long skipped[24]; static int nSkipped;
static unsigned long long url_hash(const char *u) { unsigned long long h = 1469598103934665603ull; for (; *u; u++) { h ^= (unsigned char)*u; h *= 1099511628211ull; } return h; }
void best_skip(const char *url) { if (url && *url) skipped[nSkipped++ % 24] = url_hash(url); }
static int was_skipped(const Stream *s) { unsigned long long h = url_hash(s->url); for (int i = 0; i < nSkipped && i < 24; i++) if (skipped[i] == h) return 1; return 0; }
static struct { unsigned tok, req; int on, done, fin, wait, said3, t12, t30, dur; double t0; char type[16], vid[SB_VID]; Stream *all; int n, cap; BestStatusCb status; BestDoneCb cb; void *ud; } F;
static void flow_end(void) { if (F.req) { sb_streams_cancel(F.req); F.req = 0; } F.on = 0; free(F.all); F.all = NULL; F.n = F.cap = 0; }
static void say(void) {
  if (!F.on || F.fin || !F.status) return; int slow = F.wait > 0 && app_now() - F.t0 > 2.8; char t[256], n[16]; /* only when it takes a while: some addons are slow */
  size_t k = snprintf(t, sizeof t, "%s", T("Choosing the best stream"));
  if (F.n) { snprintf(n, sizeof n, "%d", F.n); k += snprintf(t + k, sizeof t - k, "  \xc2\xb7  %s", T1("{n} found", "n", n)); }
  if (slow && k < sizeof t) { snprintf(n, sizeof n, "%d", F.wait); snprintf(t + k, sizeof t - k, "  \xc2\xb7  %s", F.wait == 1 ? T("waiting for 1 addon") : T1("waiting for {n} addons", "n", n)); }
  F.status(t, F.ud);
}
static void decide(int force) {
  if (!F.on || F.fin) return;
  double el = app_now() - F.t0;
  if (!F.done && !force && el < 10) return;
  const Stream **l = F.n ? malloc(F.n * sizeof *l) : NULL; int nl = 0; for (int i = 0; i < F.n; i++) if (!was_skipped(&F.all[i])) l[nl++] = &F.all[i]; /* never one that just failed */
  char id[SB_VID]; snprintf(id, sizeof id, "%s", F.vid); id[strcspn(id, ":")] = 0;
  BestRate r; const Stream *b = best_pick_ep(l, nl, F.dur, NULL, -1, &r, strcmp(F.type, "series") ? NULL : sb_meta_cached(F.type, id), F.vid); free(l); /* (an anime episode: dual audio first) */
  if (!b) { if (!F.done && el < 30) return; F.fin = 1; BestDoneCb cb = F.cb; void *ud = F.ud; fprintf(stderr, "[best] nothing suits this TV (%d streams)\n", F.n); flow_end(); if (cb) cb(NULL, NULL, ud); return; }
  F.fin = 1; char info[2048]; best_stream_info(b, info, sizeof info); if (strlen(info) > 160) info[160] = 0; fprintf(stderr, "[best] %s | %s\n", r.sum, info);
  if (F.status) F.status(r.sum, F.ud);
  Stream pick = *b; r.s = &pick; BestDoneCb cb = F.cb; void *ud = F.ud; flow_end(); if (cb) cb(&pick, &r, ud);
}
static void on_part(StreamGroup *g, int gi, void *ud) {
  (void)gi;
  if (F.on && !F.fin && (unsigned)(uintptr_t)ud == F.tok) {
    if (F.n + g->n > F.cap) { int nc = (F.n + g->n) * 2; void *na = realloc(F.all, (size_t)nc * sizeof *F.all); if (!na) return; F.all = na; F.cap = nc; } /* (no memory: this addon's streams left out) */
    memcpy(F.all + F.n, g->items, g->n * sizeof *g->items); F.n += g->n; say(); decide(0);
  }
  free(g->items); /* the part's streams belong to whoever receives them */
}
static void on_ans(int pending, int count, void *ud) { (void)count; if ((unsigned)(uintptr_t)ud != F.tok) return; F.wait = pending; say(); }
static void on_done(int total, void *ud) { (void)total; if ((unsigned)(uintptr_t)ud != F.tok || !F.on) return; F.req = 0; F.done = 1; decide(1); }
static void on_caps(const TvCaps *c, void *ud) { (void)c; if (!F.on || (unsigned)(uintptr_t)ud != F.tok) return; F.req = sb_streams_ex(F.type, F.vid, SB_SQ_SOURCE, on_part, on_done, on_ans, ud); }
unsigned best_choose(const char *type, const char *vid, int durMin, BestStatusCb status, BestDoneCb done, void *ud) {
  static unsigned tokN; flow_end(); memset(&F, 0, sizeof F);
  { const char *au = store_get("defaultAudioTrack", ""), *su = store_get("subsLang", ""); best_set_langs(au, su); } /* the user's audio and subtitle languages, for this choice */
  F.tok = ++tokN; F.on = 1; F.wait = -1; F.t0 = app_now(); F.dur = durMin > 0 ? durMin : 100; F.status = status; F.cb = done; F.ud = ud;
  snprintf(F.type, sizeof F.type, "%s", type); snprintf(F.vid, sizeof F.vid, "%s", vid);
  unsigned tok = F.tok; say();
  best_caps_probe(on_caps, (void *)(uintptr_t)tok);
  return tok;
}
void best_choose_cancel(unsigned tok) { if (F.on && F.tok == tok) flow_end(); }

void best_tick(void) {
  static unsigned frame; if (frame == app_frame() && frame) return; frame = app_frame(); /* safe to call from more than one place */
  int cr = 0, csure = 0, ccfg = -1, sr = 0, sok = 0; TvCaps c; double mb = 0;
  pthread_mutex_lock(&mailMu); if (mail.capsReady) { cr = 1; c = mail.caps; csure = mail.capsSure; ccfg = mail.dtsCfg; mail.capsReady = 0; } if (mail.speedReady) { sr = 1; sok = mail.speedOk; mb = mail.mbps; mail.speedReady = 0; } pthread_mutex_unlock(&mailMu);
  if (cr) caps_landed(&c, csure, ccfg);
  if (sr) speed_landed(sok, mb);
  if (F.on) { double el = app_now() - F.t0;
    if (!F.said3 && el >= 3) { F.said3 = 1; say(); }
    if (F.on && !F.t12 && el >= 10.1) { F.t12 = 1; decide(0); }
    if (F.on && !F.t30 && el >= 30.1) { F.t30 = 1; decide(1); } }
}
#endif

/* ---- formats this TV refused (see best.h) ---- */
static const char *const FMT_KEY[5] = { "refAv1", "refHevc10", "refDv", "ref4k", "refHdr" };
static int fmt_bit(int fmt) { for (int i = 0; i < 5; i++) if (fmt == 1 << i) return i; return -1; }
const char *best_fmt_word(int fmt) { static const char *const W[5] = { "AV1", "HEVC 10-bit", "Dolby Vision", "4K", "HDR" }; int b = fmt_bit(fmt); return b >= 0 ? W[b] : "?"; }
int best_fmt_of(const char *label) {
  char l[2048]; lower(label ? label : "", l, sizeof l); blank(l, "._-[]()"); int f = 0;
  int ten = has_word(l, "10bit") || strstr(l, "10 bit") != NULL, hevc = has_word(l, "x265") || has_word(l, "hevc") || has_word(l, "h265") || strstr(l, "h 265") != NULL;
  if (has_word(l, "av1")) f |= FMT_AV1;
  if (hevc && ten) f |= FMT_HEVC10;
  if (has_word(l, "dv") || has_word(l, "dovi") || has_word(l, "dolby vision")) f |= FMT_DV;
  if (has_word(l, "hdr") || has_word(l, "hdr10") || strstr(l, "hdr10+") || has_word(l, "hlg")) f |= FMT_HDR;
  { const char *r = best_res_of(label ? label : ""); if (r && !strcmp(r, "4K")) f |= FMT_4K; }
  return f; }
/* the likeliest cause, the rarest support first: AV1, Dolby Vision with no HDR to fall back on, HEVC 10-bit, HDR, 4K */
int best_fmt_blame(const char *label) { int f = best_fmt_of(label);
  if (f & FMT_AV1) return FMT_AV1; if ((f & FMT_DV) && !(f & FMT_HDR)) return FMT_DV; if (f & FMT_HEVC10) return FMT_HEVC10; if (f & FMT_HDR) return FMT_HDR; if (f & FMT_4K) return FMT_4K; return 0; }
#ifndef SB_BEST_PURE
static int fmt_count(int b) { return (int)js_num(store_node("tvCaps2"), FMT_KEY[b], 0); }
static void fmt_set(int b, int v) { const cJSON *o = store_node("tvCaps2"); cJSON *n = cJSON_IsObject(o) ? cJSON_Duplicate(o, 1) : cJSON_CreateObject(); if (!n) return;
  cJSON_DeleteItemFromObjectCaseSensitive(n, FMT_KEY[b]); if (v > 0) cJSON_AddNumberToObject(n, FMT_KEY[b], v); store_set_node("tvCaps2", n); capsKnown = -1; } /* (the caps read again with it) */
int best_fmt_avoided(int fmt) { int b = fmt_bit(fmt); return b >= 0 && fmt_count(b) >= 2; }
void best_fmt_refused(int fmt) { int b = fmt_bit(fmt); if (b < 0) return; int v = fmt_count(b) + 1; fmt_set(b, v);
  fprintf(stderr, "[best] the TV refused %s (%d time%s)%s\n", best_fmt_word(fmt), v, v == 1 ? "" : "s", v == 2 ? ": avoided from now on" : ""); }
void best_fmt_played(int fmts) { for (int b = 0; b < 5; b++) if ((fmts & (1 << b)) && fmt_count(b) > 0) { fmt_set(b, 0); fprintf(stderr, "[best] %s played: its refusals forgotten\n", best_fmt_word(1 << b)); } }
#else
int best_fmt_avoided(int fmt) { (void)fmt; return 0; } /* (the scoring test: nothing learned) */
void best_fmt_refused(int fmt) { (void)fmt; }
void best_fmt_played(int fmts) { (void)fmts; }
#endif
