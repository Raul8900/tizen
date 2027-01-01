/* Phase 4 USB-only store tests: WI-011 lock-free reads, separate internal/USB
   write counters, clearGen any-mismatch wipe, legacy internal cleanup of both
   video-cache-v1 and resume-cache-v1, and USB free-space isolation. */
#undef NDEBUG
#include "core/vcstore.h"
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MIB 1048576LL

static pthread_mutex_t freeMu = PTHREAD_MUTEX_INITIALIZER;
static long long mockInternalFree = 4LL << 30;
static long long mockUsbFree = 8LL << 30;

long long store_free_bytes(void) {
  pthread_mutex_lock(&freeMu);
  long long v = mockInternalFree;
  pthread_mutex_unlock(&freeMu);
  return v;
}
long long vcs_usb_free_bytes(const char *dir) {
  (void)dir;
  pthread_mutex_lock(&freeMu);
  long long v = mockUsbFree;
  pthread_mutex_unlock(&freeMu);
  return v;
}
static void set_free(long long internalBytes, long long usbBytes) {
  pthread_mutex_lock(&freeMu);
  mockInternalFree = internalBytes;
  mockUsbFree = usbBytes;
  pthread_mutex_unlock(&freeMu);
}

static VcsFile make_file(int id, long long size, int64_t used) {
  VcsFile f = {0};
  f.kind = 1;
  f.scope.b[0] = (unsigned char)id;
  f.request.b[1] = (unsigned char)id;
  f.validator.b[2] = (unsigned char)id;
  f.prefix.b[3] = (unsigned char)id;
  f.size = size;
  f.checked = used;
  f.used = used;
  return f;
}

static void fill_pattern(unsigned char *buf, int len, unsigned seed) {
  for (int i = 0; i < len; i++) buf[i] = (unsigned char)((seed * 31u + (unsigned)i * 17u) & 0xffu);
}

static int file_exists(const char *p) {
  struct stat st;
  return lstat(p, &st) == 0;
}

static int count_block_files(const char *dir) {
  DIR *d = opendir(dir);
  if (!d) return -1;
  int n = 0;
  struct dirent *de;
  while ((de = readdir(d))) {
    if (de->d_name[0] == 'b' && strlen(de->d_name) == 5) n++;
  }
  closedir(d);
  return n;
}

/* 1. WI-011: Concurrent readers & writer hammering the same store without deadlock or corruption. */
typedef struct {
  VcsStore *store;
  unsigned serial;
  long long offset;
  unsigned char *expected;
  int stop;
  int readsOk;
} ConcCtx;

static void *conc_reader(void *arg) {
  ConcCtx *c = arg;
  unsigned char *buf = malloc(VCS_BLOCK);
  assert(buf);
  while (!__atomic_load_n(&c->stop, __ATOMIC_ACQUIRE)) {
    int n = vcs_s_read(c->store, c->serial, c->offset, buf, VCS_BLOCK);
    if (n > 0) {
      assert(n == VCS_BLOCK);
      assert(memcmp(buf, c->expected, VCS_BLOCK) == 0);
      __atomic_add_fetch(&c->readsOk, 1, __ATOMIC_RELAXED);
    }
  }
  free(buf);
  return NULL;
}

static void test_wi011_concurrent_reads_and_writes(const char *root) {
  char dir[1024];
  snprintf(dir, sizeof dir, "%s/wi011-usb", root);
  set_free(4LL << 30, 8LL << 30);
  VcsStore *u = vcs_new(1);
  assert(u && vcs_s_configure(u, dir, 32, 1));
  VcsFile f = make_file(1, 2LL << 30, time(NULL));
  assert(vcs_s_begin(u, 1, &f, 0));

  unsigned char *blk0 = malloc(VCS_BLOCK), *other = malloc(VCS_BLOCK);
  assert(blk0 && other);
  fill_pattern(blk0, VCS_BLOCK, 11);
  assert(vcs_s_put(u, 1, 0, blk0, VCS_BLOCK, 1));

  ConcCtx ctx = { u, 1, 0, blk0, 0, 0 };
  pthread_t r1, r2;
  assert(!pthread_create(&r1, NULL, conc_reader, &ctx));
  assert(!pthread_create(&r2, NULL, conc_reader, &ctx));

  /* Concurrently write 24 blocks (forcing eviction in 32 MiB store) while readers hammer block 0. */
  for (int i = 1; i <= 24; i++) {
    fill_pattern(other, VCS_BLOCK, (unsigned)(100 + i));
    assert(vcs_s_put(u, 1, (long long)i * VCS_BLOCK, other, VCS_BLOCK, 0));
    VcsWindow w;
    vcs_s_window(u, 1, (long long)i * VCS_BLOCK, &w);
    assert(w.cached > 0);
  }
  __atomic_store_n(&ctx.stop, 1, __ATOMIC_RELEASE);
  assert(!pthread_join(r1, NULL));
  assert(!pthread_join(r2, NULL));
  assert(ctx.readsOk > 0);
  assert(vcs_s_end(u, 1, 0));
  vcs_free(u);
  free(blk0);
  free(other);
  printf("PASS test_wi011_concurrent_reads_and_writes (%d concurrent reads)\n", ctx.readsOk);
}

/* 2. Separate internal vs USB write counters. */
static void test_separate_write_counters(const char *root) {
  char idir[1024], udir[1024];
  snprintf(idir, sizeof idir, "%s/cnt-int", root);
  snprintf(udir, sizeof udir, "%s/cnt-usb", root);
  set_free(4LL << 30, 8LL << 30);

  long long i0 = vcs_internal_bytes_written();
  long long u0 = vcs_usb_bytes_written();
  long long t0 = vcs_bytes_written();
  assert(t0 == i0 + u0);

  VcsStore *si = vcs_new(0);
  VcsStore *su = vcs_new(1);
  assert(si && su);
  assert(vcs_s_configure(si, idir, 64, 1));
  assert(vcs_s_configure(su, udir, 64, 1));

  VcsFile f = make_file(2, 1LL << 30, time(NULL));
  assert(vcs_s_begin(si, 10, &f, 0));
  assert(vcs_s_begin(su, 10, &f, 0));

  unsigned char *buf = malloc(VCS_BLOCK);
  assert(buf);
  fill_pattern(buf, VCS_BLOCK, 22);

  /* Write ONLY to internal store -> usb counter MUST stay unchanged. */
  long long uBefore = vcs_usb_bytes_written();
  long long iBefore = vcs_internal_bytes_written();
  assert(vcs_s_put(si, 10, 0, buf, VCS_BLOCK, 1));
  assert(vcs_internal_bytes_written() - iBefore >= VCS_BLOCK);
  assert(vcs_usb_bytes_written() == uBefore);

  /* Write ONLY to USB store -> internal counter MUST stay unchanged. */
  iBefore = vcs_internal_bytes_written();
  uBefore = vcs_usb_bytes_written();
  assert(vcs_s_put(su, 10, 0, buf, VCS_BLOCK, 0));
  assert(vcs_usb_bytes_written() - uBefore >= VCS_BLOCK);
  assert(vcs_internal_bytes_written() == iBefore);
  assert(vcs_bytes_written() == vcs_internal_bytes_written() + vcs_usb_bytes_written());

  assert(vcs_s_end(si, 10, 0));
  assert(vcs_s_end(su, 10, 0));
  vcs_free(si);
  vcs_free(su);
  free(buf);
  printf("PASS test_separate_write_counters\n");
}

/* 3. clearGen: ANY mismatch (missing, lower after reinstall, or higher after Clear/Off) wipes USB before reuse. */
static void test_clear_gen_any_mismatch_wipes(const char *root) {
  char udir[1024], genPath[1152];
  snprintf(udir, sizeof udir, "%s/gen-usb", root);
  snprintf(genPath, sizeof genPath, "%s/clear.gen", udir);
  set_free(4LL << 30, 8LL << 30);

  unsigned char *buf = malloc(VCS_BLOCK);
  assert(buf);
  fill_pattern(buf, VCS_BLOCK, 33);
  VcsFile f = make_file(3, 1LL << 30, time(NULL));

  VcsStore *u = vcs_new(1);
  assert(u && vcs_s_configure(u, udir, 64, 1));
  assert(vcs_s_check_gen(u, "0000000000000002"));
  assert(vcs_s_begin(u, 1, &f, 0));
  assert(vcs_s_put(u, 1, 0, buf, VCS_BLOCK, 1));
  assert(vcs_s_end(u, 1, 0));
  vcs_free(u);

  /* Reopen with SAME generation -> data survives! */
  u = vcs_new(1);
  assert(u && vcs_s_configure(u, udir, 64, 0));
  assert(vcs_s_check_gen(u, "0000000000000002"));
  VcsFile out = {0};
  assert(vcs_s_lookup(u, &f.scope, &f.request, &out) == 2);
  vcs_free(u);

  /* Reopen with vcs_s_configure_gen + LOWER generation (reinstall) -> wipes BEFORE room()! */
  u = vcs_new(1);
  assert(u && vcs_s_configure_gen(u, udir, 64, 0, "0000000000000001"));
  assert(vcs_s_lookup(u, &f.scope, &f.request, &out) == 0);
  assert(count_block_files(udir) == 0);

  /* Unplug/replug at the SAME mount path via vcs_s_reset(): reloads fresh from disk! */
  assert(vcs_s_begin(u, 2, &f, 0));
  assert(vcs_s_put(u, 2, 0, buf, VCS_BLOCK, 1));
  assert(vcs_s_end(u, 2, 0));
  vcs_s_reset(u);
  /* Replug same drive (matching gen) -> data survives! */
  assert(vcs_s_configure_gen(u, udir, 64, 0, "0000000000000001"));
  assert(vcs_s_lookup(u, &f.scope, &f.request, &out) == 2);
  /* Swap/replug with HIGHER generation (Clear/Off while unplugged) -> MUST WIPE before reuse! */
  vcs_s_reset(u);
  assert(vcs_s_configure_gen(u, udir, 64, 0, "0000000000000009"));
  assert(vcs_s_lookup(u, &f.scope, &f.request, &out) == 0);
  assert(count_block_files(udir) == 0);

  /* Write again, remove clear.gen (missing) -> MUST WIPE and recreate clear.gen! */
  assert(vcs_s_begin(u, 3, &f, 0));
  assert(vcs_s_put(u, 3, 0, buf, VCS_BLOCK, 1));
  assert(vcs_s_end(u, 3, 0));
  vcs_free(u);
  assert(unlink(genPath) == 0);

  u = vcs_new(1);
  assert(u && vcs_s_configure_gen(u, udir, 64, 0, "0000000000000009"));
  assert(vcs_s_lookup(u, &f.scope, &f.request, &out) == 0);
  assert(file_exists(genPath));
  vcs_free(u);
  free(buf);
  printf("PASS test_clear_gen_any_mismatch_wipes\n");
}

/* 4. Legacy internal cleanup removes BOTH video-cache-v1 and resume-cache-v1, leaving unrelated files intact. */
static void test_legacy_migration_cleanup(const char *root) {
  char migRoot[1024], legDir[1152], resDir[1152], keepFile[1152], f1[1200], f2[1200], r1[1200], r2[1200];
  snprintf(migRoot, sizeof migRoot, "%s/mig", root);
  snprintf(legDir, sizeof legDir, "%s/video-cache-v1", migRoot);
  snprintf(resDir, sizeof resDir, "%s/resume-cache-v1", migRoot);
  snprintf(keepFile, sizeof keepFile, "%s/state.json", migRoot);
  assert(mkdir(migRoot, 0700) == 0);
  assert(mkdir(legDir, 0700) == 0);
  assert(mkdir(resDir, 0700) == 0);
  snprintf(f1, sizeof f1, "%s/index", legDir);
  snprintf(f2, sizeof f2, "%s/b0000", legDir);
  snprintf(r1, sizeof r1, "%s/index", resDir);
  snprintf(r2, sizeof r2, "%s/b0001", resDir);
  int fd = open(f1, O_WRONLY | O_CREAT | O_TRUNC, 0600); assert(fd >= 0); close(fd);
  fd = open(f2, O_WRONLY | O_CREAT | O_TRUNC, 0600); assert(fd >= 0); close(fd);
  fd = open(r1, O_WRONLY | O_CREAT | O_TRUNC, 0600); assert(fd >= 0); close(fd);
  fd = open(r2, O_WRONLY | O_CREAT | O_TRUNC, 0600); assert(fd >= 0); close(fd);
  fd = open(keepFile, O_WRONLY | O_CREAT | O_TRUNC, 0600); assert(fd >= 0); close(fd);

  assert(vcs_remove_legacy_dir(migRoot) == 2); /* existed and removed */
  assert(!file_exists(legDir));
  assert(!file_exists(resDir));
  assert(file_exists(keepFile));
  /* Second call when already absent returns 1 (no-op). */
  assert(vcs_remove_legacy_dir(migRoot) == 1);
  printf("PASS test_legacy_migration_cleanup\n");
}

/* 5. USB store measures USB partition free space independently of TV internal flash floor. */
static void test_usb_free_space_independent(const char *root) {
  char idir[1024], udir[1024];
  snprintf(idir, sizeof idir, "%s/free-int", root);
  snprintf(udir, sizeof udir, "%s/free-usb", root);
  set_free(100 * MIB, 4LL << 30); /* Internal flash below 192 MiB floor; USB has 4 GiB free */

  VcsStore *si = vcs_new(0);
  VcsStore *su = vcs_new(1);
  assert(si && su);
  assert(vcs_s_configure(si, idir, 64, 1));
  assert(vcs_s_configure(su, udir, 64, 1));

  VcsFile f = make_file(14, 2LL << 30, time(NULL)), out = {0};
  assert(vcs_s_lookup(si, &f.scope, &f.request, &out) == -1); /* internal blocked below floor */
  assert(vcs_s_lookup(su, &f.scope, &f.request, &out) == 0);  /* USB ready */

  unsigned char *buf = malloc(VCS_BLOCK);
  assert(buf);
  fill_pattern(buf, VCS_BLOCK, 44);
  assert(vcs_s_begin(su, 4, &f, 0));
  assert(vcs_s_put(su, 4, 0, buf, VCS_BLOCK, 0));
  assert(vcs_s_end(su, 4, 0));

  vcs_free(su);
  vcs_free(si);
  free(buf);
  printf("PASS test_usb_free_space_independent\n");
}

int main(int argc, char **argv) {
  assert(argc == 2);
  test_wi011_concurrent_reads_and_writes(argv[1]);
  test_separate_write_counters(argv[1]);
  test_clear_gen_any_mismatch_wipes(argv[1]);
  test_legacy_migration_cleanup(argv[1]);
  test_usb_free_space_independent(argv[1]);
  printf("ALL PHASE 4 TESTS PASSED\n");
  return 0;
}
