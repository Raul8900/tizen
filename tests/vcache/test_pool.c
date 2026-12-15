/* Opt-in load test. Uses up to 1 GiB of a dedicated, empty test directory.
   Simulates three high-bitrate movies with far-apart keyframe offsets. */
#include "core/vcstore.h"
#include <assert.h>
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#define MB (1024LL * 1024)
static unsigned char payload[VCS_BLOCK], check[VCS_BLOCK];
long long store_free_bytes(void) {
  struct statvfs v; assert(!statvfs(".", &v));
  return (long long)v.f_bavail * v.f_frsize;
}
static long long disk(void) {
  DIR *d = opendir("video-cache-v1"); assert(d);
  struct stat directory; assert(!fstat(dirfd(d), &directory));
  long long actual = directory.st_blocks * 512LL, logical = 0; struct dirent *de;
  while ((de = readdir(d))) {
    if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
    struct stat st; assert(!fstatat(dirfd(d), de->d_name, &st, 0));
    actual += st.st_blocks * 512LL; logical += st.st_size;
  }
  closedir(d);
  return !logical ? 0 : actual > logical ? actual : logical;
}
static VcsFile title(int n) {
  VcsFile f = {0}; f.kind = 1; f.size = 90000000000LL; f.checked = time(NULL);
  f.scope.b[0] = n; f.request.b[0] = n; f.validator.b[0] = n;
  return f;
}
int main(int argc, char **argv) {
  assert(argc == 2 && !chdir(argv[1]));
  assert(store_free_bytes() > 1400 * MB);
  assert(vcs_configure(".", 1024, 1));
  long long peak = 0;
  for (int n = 1; n <= 3; n++) {
    VcsFile f = title(n); unsigned serial = n;
    assert(vcs_begin(serial, &f, 0));
    memset(payload, n, sizeof payload);
    assert(vcs_put(serial, 0, payload, VCS_BLOCK, 1));
    assert(vcs_put(serial, f.size - VCS_BLOCK, payload, VCS_BLOCK, 1));
    long long start = (long long)n * 16000000000LL;
    for (int k = 0; k < 360; k++) {
      long long pos = start + k * (long long)VCS_BLOCK;
      memcpy(payload + 1234, &pos, sizeof pos);
      vcs_mark(serial, start, 1500000LL * n);
      assert(vcs_put(serial, pos, payload, VCS_BLOCK, 0));
      if (!(k % 32) || k == 359) {
        long long bytes = disk();
        if (bytes > peak) peak = bytes;
        assert(bytes <= 1024 * MB);
        assert(vcs_read(serial, pos, check, sizeof check) == sizeof check);
        assert(!memcmp(payload, check, sizeof check));
      }
    }
    VcsWindow w; vcs_window(serial, start, &w);
    assert(w.ahead == 360LL * VCS_BLOCK);
    assert(vcs_end(serial, 0));
    printf("title %d, contiguous %.1f MiB, combined %.1f MiB\n", n, (double)w.ahead / MB, (double)disk() / MB);
  }
  for (int n = 3; n > 0; n--) {
    VcsFile expected = title(n), saved;
    assert(vcs_lookup(&expected.scope, &expected.request, &saved) == 2);
    assert(vcs_begin(4, &saved, 1));
    long long at = (long long)n * 16000000000LL;
    assert(saved.bookmark == at && saved.positionMs == n * 1500000LL);
    assert(vcs_read(4, 0, check, VCS_BLOCK) == VCS_BLOCK && check[0] == n);
    assert(vcs_read(4, at, check, VCS_BLOCK) == VCS_BLOCK && check[0] == n);
    assert(!memcmp(check + 1234, &at, sizeof at));
    assert(vcs_read(4, saved.size - VCS_BLOCK, check, VCS_BLOCK) == VCS_BLOCK && check[0] == n);
    assert(vcs_end(4, 0));
  }
  assert(vcs_configure(".", 512, 0) && disk() <= 512 * MB);
  printf("peak %lld bytes. Resized to %lld bytes.\n", peak, disk());
  assert(vcs_configure(".", 512, 1) && disk() == 0);
  puts("verified cross-title resume, shared 1 GiB ceiling and cleanup");
  return 0;
}
