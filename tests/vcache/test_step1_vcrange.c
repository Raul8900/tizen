#include "core/vcrange.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void parse_headers(VcReply *r, const char *const *lines) {
  memset(r, 0, sizeof *r);
  for (int i = 0; lines[i]; i++) vc_header(lines[i], r);
}

int main(void) {
  /* 1. vc_torbox_cdn: TorBox API must NOT trigger early tail; CDN hosts MUST. */
  assert(!vc_torbox_cdn("https://api.torbox.app/v1/api/torrents/requestdl?token=x"));
  assert(!vc_torbox_cdn("https://torbox.app/foo"));
  assert(vc_torbox_cdn("https://nexus-078.indi.tb-cdn.st/dl/file.mkv"));
  assert(vc_torbox_cdn("https://nexus-009.erth.tb-cdn.cx/dl/file.mp4"));
  assert(!vc_torbox_cdn("https://torrentio.strem.fun/resolve/torbox/x"));
  assert(!vc_torbox_cdn("https://example.com/tb-cdn.st/file.mkv"));

  /* 2. vc_parse_location: absolute, root-relative, path-relative, CRLF/space, bad chars. */
  char out[256];
  assert(vc_parse_location("https://addon.example/a/b", "Location: https://nexus-078.indi.tb-cdn.st/f.mkv\r\n", out, sizeof out));
  assert(!strcmp(out, "https://nexus-078.indi.tb-cdn.st/f.mkv"));
  assert(vc_parse_location("https://nexus-078.indi.tb-cdn.st/dl/a?x=1", "location: /dl/b?y=2  \r\n", out, sizeof out));
  assert(!strcmp(out, "https://nexus-078.indi.tb-cdn.st/dl/b?y=2"));
  assert(vc_parse_location("https://nexus-078.indi.tb-cdn.st/dl/a?x=1", "Location: c.mkv\r\n", out, sizeof out));
  assert(!strcmp(out, "https://nexus-078.indi.tb-cdn.st/dl/c.mkv"));
  assert(vc_parse_location("https://addon.example/a/b", "Location: //nexus-078.indi.tb-cdn.st/f.mkv\r\n", out, sizeof out));
  assert(!strcmp(out, "https://nexus-078.indi.tb-cdn.st/f.mkv"));
  assert(vc_parse_location("http://addon.example/a", "Location: //cdn.example/f.mkv\r\n", out, sizeof out));
  assert(!strcmp(out, "http://cdn.example/f.mkv"));
  assert(vc_parse_location("https://host.example", "Location: c.mkv\r\n", out, sizeof out));
  assert(!strcmp(out, "https://host.example/c.mkv"));
  assert(vc_parse_location("https://host.example?x=1", "Location: /d.mkv\r\n", out, sizeof out));
  assert(!strcmp(out, "https://host.example/d.mkv"));
  assert(vc_parse_location("https://host.example?a=/b", "Location: c.mkv\r\n", out, sizeof out));
  assert(!strcmp(out, "https://host.example/c.mkv"));
  assert(!vc_parse_location("https://a.example/x", "Location: https://b.example/bad url\r\n", out, sizeof out));
  assert(!vc_parse_location("https://a.example/x", "Content-Type: video/x-matroska\r\n", out, sizeof out));

  /* 3. vc_suffix_range_ok: normal 2 MiB suffix, small file, mismatch, 200, 416, no-store. */
  const long long TWO_MIB = 2LL * 1024 * 1024;
  VcReply r;
  const char *ok_full[] = {
    "HTTP/1.1 206 Partial Content\r\n",
    "Content-Range: bytes 7902848-9999999/10000000\r\n",
    "Content-Length: 2097152\r\n",
    "Content-Type: video/x-matroska\r\n",
    "\r\n", NULL
  };
  parse_headers(&r, ok_full);
  assert(vc_suffix_range_ok(&r, TWO_MIB));

  const char *ok_small[] = {
    "HTTP/1.1 206 Partial Content\r\n",
    "Content-Range: bytes 0-99999/100000\r\n",
    "Content-Length: 100000\r\n",
    "\r\n", NULL
  };
  parse_headers(&r, ok_small);
  assert(vc_suffix_range_ok(&r, TWO_MIB));

  const char *bad_start[] = {
    "HTTP/1.1 206 Partial Content\r\n",
    "Content-Range: bytes 0-2097151/10000000\r\n",
    "Content-Length: 2097152\r\n",
    "\r\n", NULL
  };
  parse_headers(&r, bad_start);
  assert(!vc_suffix_range_ok(&r, TWO_MIB));

  const char *bad_200[] = {
    "HTTP/1.1 200 OK\r\n",
    "Content-Length: 2097152\r\n",
    "\r\n", NULL
  };
  parse_headers(&r, bad_200);
  assert(!vc_suffix_range_ok(&r, TWO_MIB));

  const char *bad_nostore[] = {
    "HTTP/1.1 206 Partial Content\r\n",
    "Content-Range: bytes 7902848-9999999/10000000\r\n",
    "Content-Length: 2097152\r\n",
    "Cache-Control: no-store\r\n",
    "\r\n", NULL
  };
  parse_headers(&r, bad_nostore);
  assert(!vc_suffix_range_ok(&r, TWO_MIB));

  const char *bad_len[] = {
    "HTTP/1.1 206 Partial Content\r\n",
    "Content-Range: bytes 7902848-9999999/10000000\r\n",
    "Content-Length: 1000\r\n",
    "\r\n", NULL
  };
  parse_headers(&r, bad_len);
  assert(!vc_suffix_range_ok(&r, TWO_MIB));

  /* 4. vc_trim_end_for_span: index > 2 MiB trims to missing prefix only. */
  assert(vc_trim_end_for_span(100, 500, 300, 600) == 300);
  assert(vc_trim_end_for_span(100, 500, 500, 800) == 500);
  assert(vc_trim_end_for_span(100, 500, 0, 200) == 500);
  assert(vc_trim_end_for_span(100, 500, 100, 400) == 500);
  assert(vc_trim_end_for_span(100, 500, 250, 250) == 500);

  printf("step1 vcrange unit tests: ALL PASSED\n");
  return 0;
}
