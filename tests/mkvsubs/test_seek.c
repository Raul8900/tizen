/* Exercise the real reader worker and UI-facing line/status APIs. Only the
   platform priority hint and ranged network transport are replaced. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#undef NDEBUG
#include <assert.h>
#include <stdatomic.h>
#include <unistd.h>
#define SB_PLAT_H
static void plat_thread_background(int priority) { (void)priority; }
#include "core/mkvsubs.c"

typedef struct { long long start, end; unsigned char *data; } Span;
static Span spans[4096];
static int count;
static long long file_size;
static atomic_int gate, blocked, finished, requests;

static void load_fixture(const char *path) {
  FILE *f = fopen(path, "rb");
  assert(f);
  unsigned char header[12];
  while (fread(header, 1, sizeof header, f) == sizeof header) {
    long long start = 0;
    long len = 0;
    for (int i = 7; i >= 0; --i) start = start * 256 + header[i];
    for (int i = 11; i >= 8; --i) len = len * 256 + header[i];
    assert(start >= file_size && len > 0 && len <= 1024 * 1024);
    assert(count < (int)(sizeof spans / sizeof spans[0]));
    Span *s = &spans[count++];
    s->start = start;
    s->end = file_size = start + len;
    s->data = malloc(len);
    assert(s->data && fread(s->data, 1, len, f) == (size_t)len);
  }
  assert(feof(f) && file_size > 30000000000LL);
  fclose(f);
}

NetRange *net_range_new(void) { return (NetRange *)spans; }
void net_range_free(NetRange *r) { (void)r; atomic_store(&finished, 1); }
int net_range_get(NetRange *r, const char *url, long long start, long len,
                  unsigned char **out, long *got, long long *total, int *status, int timeout_ms) {
  (void)r; (void)url; (void)timeout_ms;
  assert(start >= 0 && start < file_size && len > 0);
  *total = file_size;
  atomic_fetch_add(&requests, 1);
  if (atomic_load(&gate) && start > 4000000000LL && start < 12000000000LL) {
    atomic_store(&blocked, 1);
    while (atomic_load(&gate)) usleep(2000);
    *out = NULL; *got = 0; *status = 503;
    return NR_BUSY;
  }
  if (start + len > file_size) len = (long)(file_size - start);
  unsigned char *buf = calloc(1, len);
  assert(buf);
  for (int i = 0; i < count && spans[i].start < start + len; i++) {
    const Span *s = &spans[i];
    if (s->end <= start) continue;
    long long lo = start > s->start ? start : s->start;
    long long hi = start + len < s->end ? start + len : s->end;
    memcpy(buf + (lo - start), s->data + (lo - s->start), (size_t)(hi - lo));
  }
  *out = buf; *got = len; *status = 206;
  return NR_OK;
}

static int check_line(MkvSession *s, int time, double limit) {
  MkvLine lines[4];
  char text[512], expected[32];
  snprintf(expected, sizeof expected, "At %d", time);
  double then = mono();
  int ready, n;
  do {
    n = mkv_lines_at(s, 0, time + .5, lines, 4, text, sizeof text);
    ready = mkv_track_status(s, 0);
    if (n == 1 && !strcmp(lines[0].t, expected) && ready == 1) {
      printf("  %ds ready after %.3fs (%d total reads)\n", time, mono() - then, atomic_load(&requests));
      return 1;
    }
    usleep(10000);
  } while (mono() - then < limit);
  fprintf(stderr, "Missing subtitle at %ds, status %d, lines %d, reads %d\n",
          time, ready, n, atomic_load(&requests));
  return 0;
}

int main(int argc, char **argv) {
  assert(argc == 3);
  setbuf(stdout, NULL);
  load_fixture(argv[1]);
  printf("%s, %lld virtual bytes\n", argv[2], file_size);
  MkvSession *s = mkv_open_cached("mock", .5);
  assert(s);
  mkv_select(s, 0);
  mkv_set_pos(s, .5, 0);
  int ok = check_line(s, 0, 4);
  if (ok) {
    /* A far jump into a 24 MiB cluster, no contiguous cache reported yet. */
    mkv_seek(s, 5528.5);
    ok = check_line(s, 5528, 5);
  }
  if (ok) {
    /* A nearby step while the new read window is still filling. */
    mkv_seek(s, 5532.5);
    ok = check_line(s, 5532, 4);
  }
  if (ok && !strcmp(argv[2], "indexed")) {
    /* A late HTTP 503 from the old position must not back off the new one. */
    atomic_store(&gate, 1);
    mkv_seek(s, 1532.5);
    for (int i = 0; i < 300 && !atomic_load(&blocked); ++i) usleep(10000);
    assert(atomic_load(&blocked));
    mkv_seek(s, 420.5);
    atomic_store(&gate, 0);
    ok = check_line(s, 420, 3);
  }
  if (ok) {
    mkv_seek(s, 160.5);
    ok = check_line(s, 160, 5);
  }
  mkv_close(s);
  for (int i = 0; i < 200 && !atomic_load(&finished); ++i) usleep(10000);
  assert(atomic_load(&finished));
  for (int i = 0; i < count; ++i) free(spans[i].data);
  return ok ? 0 : 1;
}
