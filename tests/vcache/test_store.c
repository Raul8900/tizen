/* Run in an empty test root. No network or app state. */
#undef NDEBUG /* The assertions drive the fixture even in an optimized test build. */
#include "core/vcrange.h"
#include "core/vcstore.h"
#include <assert.h>
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MB 1048576LL
static long long available = 8LL << 30;
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static int blocked;
static void wait_while(int state) {
  struct timespec deadline;
  assert(!clock_gettime(CLOCK_REALTIME, &deadline));
  deadline.tv_sec += 10;
  while (blocked == state) assert(!pthread_cond_timedwait(&changed, &gate, &deadline));
}
long long store_free_bytes(void) {
  pthread_mutex_lock(&gate);
  if (blocked == 1) {
    blocked = 2;
    pthread_cond_broadcast(&changed);
    wait_while(2);
  }
  pthread_mutex_unlock(&gate);
  return available;
}
static unsigned char data[VCS_BLOCK], readback[VCS_BLOCK];
static void *write_ahead(void *arg) {
  assert(vcs_put(1, *(long long *)arg, data, VCS_BLOCK, 0));
  return NULL;
}
/* Simulate flash writeback blocking the writer in its free-space check.
   Readers must be able to progress before that operation is released. */
static void concurrent_read(long long at) {
  pthread_t t;
  pthread_mutex_lock(&gate);
  blocked = 1;
  assert(!pthread_create(&t, NULL, write_ahead, &at));
  wait_while(1);
  pthread_mutex_unlock(&gate);
  assert(vcs_read(1, 4096, readback, 1024) == 1024 && !memcmp(data + 4096, readback, 1024));
  assert(!vcs_read(1, at, readback, 1024));
  pthread_mutex_lock(&gate);
  blocked = 0;
  pthread_cond_broadcast(&changed);
  pthread_mutex_unlock(&gate);
  assert(!pthread_join(t, NULL));
  assert(vcs_read(1, at, readback, 1024) == 1024 && !memcmp(data, readback, 1024));
}
static VcsFile sample(int id) {
  VcsFile f = {0}; f.kind = 1; f.scope.b[0] = id; f.request.b[1] = id; f.validator.b[2] = id;
  f.size = 90000000000LL; f.checked = time(NULL); return f;
}
static void ranges(void) {
  long long a, b, total = 90000000000LL;
  assert(vc_range(NULL, total, &a, &b) && a == 0 && b == total);
  assert(vc_range("bytes=8589934592-", total, &a, &b) && a == 8589934592LL && b == total);
  assert(vc_range("bytes=-2048", total, &a, &b) && a == total-2048 && b == total);
  assert(vc_range("bytes=0-0", total, &a, &b) && a == 0 && b == 1);
  assert(vc_range("ByTeS=1-99999999999", total, &a, &b) && a == 1 && b == total);
  const char *invalid[] = {"bytes=-0", "bytes=123-5", "bytes=90000000000-", "bytes=x-y",
    "bytes=0-1,5-6", "bytes=9223372036854775808-", "bytes=1-2a", "bad", ""};
  for (unsigned i = 0; i < sizeof invalid / sizeof invalid[0]; i++)
    assert(!vc_range(invalid[i], total, &a, &b));
  assert(vc_eligible("https://example.test/api", "User-Agent: test\nReferer: video\n"));
  assert(!vc_eligible("http://127.0.0.1:8080/part", ""));
  assert(!vc_eligible("https://x/live.M3U8?x=1", ""));
  assert(!vc_eligible("https://x/stream.mpd", ""));
  assert(!vc_eligible("https://x/video", "Range: bytes=0-\n"));
  assert(!vc_eligible("file:///tmp/file.mp4", ""));
  assert(!vc_eligible("https://user:pass@x/a.mp4", ""));
  assert(vc_torbox("https://api.torbox.app/test"));
  assert(vc_torbox("https://edge.indi.tb-cdn.pw/file"));
  assert(vc_torbox("https://edge.TB-CDN.EARTH:443/file"));
  assert(!vc_torbox("https://edge.tb-cdn.pw.example.org/"));
  assert(!vc_torbox("https://othertb-cdn.pw/file"));
  assert(!vc_torbox("https://torbox.app.fake.invalid/torbox.app"));
  assert(!vc_torbox("https://nottorbox.app/"));
  assert(!vc_torbox("https://torbox.app@host.test/"));
  assert(!vc_eligible("https://example.test/file.mp4", "Authorization: Bearer dummy\n"));
  assert(!vc_eligible("https://example.test/file.mp4", "Cookie: x=y\n"));
  VcReply r;
  vc_header("HTTP/1.1 302 Found\r\n", &r);
  vc_header("Cache-Control: no-store\r\n", &r); vc_header("\r\n", &r);
  vc_header("HTTP/2 206\r\n", &r);
  vc_header("Content-Range: bytes 8589934592-8589935615/90000000000\r\n", &r);
  vc_header("Content-Length: 1024\r\n", &r);
  vc_header("ETag: \"fileA\"\r\n", &r); vc_header("\r\n", &r);
  assert(vc_reply_ok(&r, 8589934592LL, 8589935616LL) && !strcmp(r.etag, "\"fileA\""));
  assert(!vc_reply_ok(&r, 8589934593LL, 8589935616LL));
  assert(!vc_reply_ok(&r, 8589934592LL, 8589935620LL));
  const char *bad[] = {"Content-Encoding: gzip", "Content-Type: application/vnd.apple.mpegurl",
    "Content-Type: text/html", "Content-Length: 1000", "Content-Range: bytes 1-2/2",
    "Cache-Control: private, no-store", "Vary: *", "ETag: \"a\" \"b\"",
    "Cache-Control: max-age=invalid, no-store"};
  for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
    vc_header("HTTP/1.1 206 Partial Content", &r);
    vc_header("Content-Range: bytes 0-10/11", &r);
    vc_header(bad[i], &r); vc_header("\r\n", &r);
    assert(!vc_reply_ok(&r, 0, 11));
  }
  /* RFC 9111 freshness: Age, Expires, must-revalidate, quoted strings & delimiters. */
  int rev = 0;
  vc_header("HTTP/1.1 206 Partial Content\r\n", &r);
  vc_header("Content-Range: bytes 0-10/11\r\n", &r);
  vc_header("Cache-Control: public, max-age=3600, must-revalidate\r\n", &r);
  vc_header("Age: 50\r\n", &r); vc_header("\r\n", &r);
  assert(vc_reply_ok(&r, 0, 11));
  assert(vc_fresh_seconds(&r, 1, 1000, &rev) == 3550 && !rev);
  assert(vc_fresh_seconds(&r, 0, 1000, &rev) == 300 && !rev);

  vc_header("HTTP/1.1 206 Partial Content\r\n", &r);
  vc_header("Content-Range: bytes 0-10/11\r\n", &r);
  vc_header("Cache-Control: public, max-age=120, must-revalidate\r\n", &r);
  vc_header("Age: 50\r\n", &r); vc_header("\r\n", &r);
  assert(vc_fresh_seconds(&r, 1, 1000, &rev) == 70 && !rev);

  vc_header("HTTP/1.1 206 Partial Content\r\n", &r);
  vc_header("Content-Range: bytes 0-10/11\r\n", &r);
  vc_header("Cache-Control: public, max-age=60\r\n", &r);
  vc_header("Age: 60\r\n", &r); vc_header("\r\n", &r);
  assert(vc_fresh_seconds(&r, 1, 1000, &rev) == 0 && rev);

  vc_header("HTTP/1.1 206 Partial Content\r\n", &r);
  vc_header("Content-Range: bytes 0-10/11\r\n", &r);
  vc_header("Cache-Control: private, must-revalidate\r\n", &r); vc_header("\r\n", &r);
  assert(vc_fresh_seconds(&r, 1, 1000, &rev) == 0 && rev);

  vc_header("HTTP/1.1 206 Partial Content\r\n", &r);
  vc_header("Content-Range: bytes 0-10/11\r\n", &r);
  vc_header("Cache-Control: private\r\n", &r); vc_header("\r\n", &r);
  assert(vc_fresh_seconds(&r, 1, 1000, &rev) == VC_TORBOX_FRESH_MAX && !rev);
  assert(vc_fresh_seconds(&r, 0, 1000, &rev) == 0 && !rev);

  vc_header("HTTP/1.1 206 Partial Content\r\n", &r);
  vc_header("Content-Range: bytes 0-10/11\r\n", &r);
  vc_header("Date: Sun, 20 Dec 2026 14:00:00 GMT\r\n", &r);
  vc_header("Expires: Sun, 20 Dec 2026 14:02:30 GMT\r\n", &r);
  vc_header("Age: 30\r\n", &r); vc_header("\r\n", &r);
  assert(vc_fresh_seconds(&r, 1, 1000, &rev) == 120 && !rev);

  vc_header("HTTP/1.1 206 Partial Content\r\n", &r);
  vc_header("Content-Range: bytes 0-10/11\r\n", &r);
  vc_header("Expires: 0\r\n", &r); vc_header("\r\n", &r);
  assert(vc_fresh_seconds(&r, 1, 1000, &rev) == 0 && rev);

  vc_header("HTTP/1.1 206 Partial Content\r\n", &r);
  vc_header("Content-Range: bytes 0-10/11\r\n", &r);
  vc_header("Expires: 0\r\n", &r);
  vc_header("Cache-Control: max-age=180\r\n", &r); vc_header("\r\n", &r);
  assert(vc_fresh_seconds(&r, 1, 1000, &rev) == 180 && !rev);

  vc_header("HTTP/1.1 206 Partial Content\r\n", &r);
  vc_header("Content-Range: bytes 0-10/11\r\n", &r);
  vc_header("Cache-Control: no-store-ext, no-cache-ext, max-age=\"90\"\r\n", &r); vc_header("\r\n", &r);
  assert(vc_reply_ok(&r, 0, 11) && vc_fresh_seconds(&r, 1, 1000, &rev) == 90 && !rev);

  vc_header("HTTP/1.1 206 Partial Content\r\n", &r);
  vc_header("Content-Range: bytes 0-10/11\r\n", &r);
  vc_header("Cache-Control: no-cache=\"Set-Cookie, ETag\", max-age=180\r\n", &r); vc_header("\r\n", &r);
  assert(vc_fresh_seconds(&r, 1, 1000, &rev) == 0 && rev);

  vc_header("HTTP/1.1 206 Partial Content\r\n", &r);
  vc_header("Content-Range: bytes 0-10/11\r\n", &r);
  vc_header("Cache-Control: max-age=0\r\n", &r); vc_header("\r\n", &r);
  assert(vc_fresh_seconds(&r, 1, 1000, &rev) == 0 && rev);

  /* Retry-After parsing on 429/5xx (delta-seconds, HTTP-date, defaults, clamping). */
  vc_header("HTTP/1.1 302 Found\r\n", &r);
  vc_header("Retry-After: 30\r\n", &r); vc_header("\r\n", &r);
  vc_header("HTTP/1.1 429 Too Many Requests\r\n", &r);
  vc_header("Retry-After: 12\r\n", &r); vc_header("\r\n", &r);
  assert(r.code == 429 && vc_retry_after(&r, 1000, 5, 60) == 12);

  vc_header("HTTP/1.1 503 Service Unavailable\r\n", &r);
  vc_header("Retry-After: 0\r\n", &r); vc_header("\r\n", &r);
  assert(r.code == 503 && vc_retry_after(&r, 1000, 5, 60) == 1);

  vc_header("HTTP/1.1 503 Service Unavailable\r\n", &r);
  vc_header("Retry-After: 999\r\n", &r); vc_header("\r\n", &r);
  assert(vc_retry_after(&r, 1000, 5, 60) == 60);

  vc_header("HTTP/1.1 503 Service Unavailable\r\n", &r); vc_header("\r\n", &r);
  assert(vc_retry_after(&r, 1000, 5, 60) == 5);

  vc_header("HTTP/1.1 429 Too Many Requests\r\n", &r);
  vc_header("Retry-After: soon\r\n", &r); vc_header("\r\n", &r);
  assert(vc_retry_after(&r, 1000, 5, 60) == 5);

  vc_header("HTTP/1.1 503 Service Unavailable\r\n", &r);
  vc_header("Date: Sun, 20 Dec 2026 14:00:00 GMT\r\n", &r);
  vc_header("Retry-After: Sun, 20 Dec 2026 14:00:15 GMT\r\n", &r); vc_header("\r\n", &r);
  assert(vc_retry_after(&r, 1000, 5, 60) == 15);
}
static long long bytes_on_disk(void) {
  DIR *d = opendir("video-cache-v1"); assert(d);
  struct dirent *de; long long sum = 0;
  while ((de = readdir(d))) {
    if (de->d_name[0] == '.') continue;
    char p[512]; struct stat st;
    snprintf(p, sizeof p, "video-cache-v1/%s", de->d_name);
    assert(!stat(p, &st)); sum += st.st_blocks * 512LL;
  }
  closedir(d); return sum;
}

int main(int argc, char **argv) {
  assert(argc == 3 && !chdir(argv[1])); ranges();
  VcsFile f = sample(1), other = sample(2), out = {0};
  long long at = 82LL << 30, end;
  for (int i = 0; i < VCS_BLOCK; i++) data[i] = (unsigned char)(i * 31 + 17);
  if (!strcmp(argv[2], "save")) {
    long long w0 = vcs_bytes_written();
    assert(vcs_configure(".", 32, 1));
    assert(vcs_begin(1, &f, 0));
    assert(vcs_put(1, 0, data, VCS_BLOCK, 1));
    concurrent_read(at);
    assert(vcs_put(1, at + VCS_BLOCK - 4096, data + VCS_BLOCK - 8192, 8192, 0));
    assert(vcs_gap(1, at, &end) == at + VCS_BLOCK + 4096 && end == f.size);
    assert(vcs_gap(1, 3 * MB, &end) == 3 * MB && end == at);
    assert(!vcs_read(1, 4 * MB, readback, 100));
    assert(!vcs_put(1, f.size - 20, data, 21, 0));
    vcs_mark(1, at, 4400000); assert(vcs_end(1, 0));
    assert(vcs_bytes_written() > w0 + 2 * VCS_BLOCK + 4096);
    assert(!vcs_read(1, at, readback, 100));
    assert(!vcs_put(1, at, data, 100, 0));
    puts("saved noncontiguous 64-bit offsets");
  } else if (!strcmp(argv[2], "restore")) {
    assert(vcs_configure(".", 32, 0));
    assert(!vcs_lookup(&other.scope, &f.request, &out));
    assert(vcs_lookup(&f.scope, &other.request, &out) == 1);
    assert(vcs_lookup(&f.scope, &f.request, &out) == 2 && out.bookmark == at && out.positionMs == 4400000);
    assert(vcs_begin(2, &out, 1));
    assert(vcs_read(2, at, readback, VCS_BLOCK) == VCS_BLOCK && !memcmp(data, readback, VCS_BLOCK));
    assert(vcs_read(2, at + VCS_BLOCK, readback, 4096) == 4096);
    int fd = open("video-cache-v1/b0000", O_WRONLY); assert(fd >= 0);
    assert(write(fd, "!", 1) == 1); close(fd);
    assert(!vcs_read(2, 0, readback, 100)); /* bad CRC */
    assert(vcs_end(2, 0));
    assert(vcs_begin(3, &other, 0));
    for (int i = 0; i < 48; i++) {
      long long pos = (long long)i * VCS_BLOCK;
      vcs_mark(3, pos, i * 1000);
      assert(vcs_put(3, pos, data, VCS_BLOCK, 0));
      assert(bytes_on_disk() <= 32 * MB);
      assert(vcs_read(3, pos, readback, sizeof readback) == VCS_BLOCK);
    }
    VcsWindow w; vcs_window(3, 47 * VCS_BLOCK, &w);
    assert(w.cached <= w.capacity && w.capacity == 28 * MB && w.ahead == VCS_BLOCK);
    assert(vcs_read(3, 0, readback, 100) == 100);
    assert(vcs_end(3, 0));
    assert(vcs_configure(".", 18, 0) && bytes_on_disk() <= 18 * MB);
    assert(vcs_begin(4, &other, 1));
    available = 150 * MB;
    assert(!vcs_put(4, 50 * VCS_BLOCK, data, VCS_BLOCK, 0));
    assert(vcs_end(4, 0));
    assert(vcs_lookup(&other.scope, &other.request, &out) < 0);
    available = 800 * MB;
    assert(vcs_configure(".", 0, 0) && !bytes_on_disk());
    assert(!vcs_begin(5, &f, 0));
    assert(vcs_configure(".", 512, 0) && vcs_begin(6, &f, 0));
    assert(vcs_put(6, at, data, VCS_BLOCK, 0));
    assert(vcs_end(6, 0));
    assert(!truncate("video-cache-v1/index", 9));
    puts("verified CRC, shared ceiling, eviction, low storage, shrink, Off");
  } else {
    assert(!strcmp(argv[2], "damaged") && vcs_configure(".", 1024, 0));
    assert(!vcs_lookup(&f.scope, &f.request, &out));
    assert(vcs_configure(".", 1024, 1) && !bytes_on_disk());
    puts("recovered corrupt index and cleared orphan payloads");
    /* Each fragment consumes a whole slot. Force eviction with the decoder
       far from the previous bookmark and keep the entire next 32 MiB hot. */
    assert(vcs_configure(".", 132, 1) && vcs_begin(7, &f, 0));
    vcs_focus(7, at);
    for (int i = 0; i < 16; i++) assert(vcs_put(7, at + i * VCS_BLOCK, data, 4096, 0));
    for (int i = 0; i < 64; i++) assert(vcs_put(7, (6 + i) * MB, data, 4096, 0));
    for (int i = 0; i < 16; i++) assert(vcs_read(7, at + i * VCS_BLOCK, readback, 4096) == 4096);
    /* WI-012: an active seek-prefetch hint far from the playhead must survive
       eviction in a full cache (ranked 7, never self-evicted as rank 1). */
    long long hintAt = 50000000000LL;
    vcs_hint(7, hintAt, hintAt + 16 * MB);
    for (int i = 0; i < 8; i++) assert(vcs_put(7, hintAt + i * VCS_BLOCK, data, 4096, 0));
    for (int i = 0; i < 32; i++) assert(vcs_put(7, (80 + i) * MB, data, 4096, 0));
    for (int i = 0; i < 8; i++) assert(vcs_read(7, hintAt + i * VCS_BLOCK, readback, 4096) == 4096);
    vcs_hint(7, -1, 0);
    assert(vcs_end(7, 0) && vcs_configure(".", 0, 1) && !bytes_on_disk());
    puts("verified independent reads under write pressure, decoder read-ahead and hint retention");
  }
  return 0;
}
