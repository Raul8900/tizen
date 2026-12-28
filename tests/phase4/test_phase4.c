/* Phase 4 tests: WI-011 lock-free reads, separate internal/USB write counters,
   clearGen any-mismatch wipe, legacy video-cache-v1 migration, atomic outward
   bookmark snapshot replacement (with reuse, rollback/interruption safety,
   oldest-title-first eviction, and 192 MiB internal free floor), and separate
   USB vs internal free-space accounting. */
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

/* 4. Legacy internal video-cache-v1 one-time cleanup leaves resume-cache-v1 untouched. */
static void test_legacy_migration_cleanup(const char *root) {
  char migRoot[1024], legDir[1152], resDir[1152], f1[1200], f2[1200], r1[1200];
  snprintf(migRoot, sizeof migRoot, "%s/mig", root);
  snprintf(legDir, sizeof legDir, "%s/video-cache-v1", migRoot);
  snprintf(resDir, sizeof resDir, "%s/resume-cache-v1", migRoot);
  assert(mkdir(migRoot, 0700) == 0);
  assert(mkdir(legDir, 0700) == 0);
  assert(mkdir(resDir, 0700) == 0);
  snprintf(f1, sizeof f1, "%s/index", legDir);
  snprintf(f2, sizeof f2, "%s/b0000", legDir);
  snprintf(r1, sizeof r1, "%s/index", resDir);
  int fd = open(f1, O_WRONLY | O_CREAT | O_TRUNC, 0600); assert(fd >= 0); close(fd);
  fd = open(f2, O_WRONLY | O_CREAT | O_TRUNC, 0600); assert(fd >= 0); close(fd);
  fd = open(r1, O_WRONLY | O_CREAT | O_TRUNC, 0600); assert(fd >= 0); close(fd);

  assert(vcs_remove_legacy_dir(migRoot) == 2); /* existed and removed */
  assert(!file_exists(legDir));
  assert(file_exists(r1));
  /* Second call when already absent returns 1 (no-op). */
  assert(vcs_remove_legacy_dir(migRoot) == 1);
  printf("PASS test_legacy_migration_cleanup\n");
}

/* Snapshot fixture callback */
typedef struct {
  long long offsets[32];
  unsigned seeds[32];
  int count;
  int failAt;
  int delayMs;
} MockSnap;

static int mock_snap_fetch(void *ud, int idx, long long *offset, unsigned char *buf) {
  MockSnap *m = ud;
  if (idx < 0 || idx >= m->count) return 0;
  if (m->failAt >= 0 && idx >= m->failAt) return -1;
  if (m->delayMs > 0) {
    struct timespec ts = { m->delayMs / 1000, (m->delayMs % 1000) * 1000000L };
    nanosleep(&ts, NULL);
  }
  *offset = m->offsets[idx];
  fill_pattern(buf, VCS_BLOCK, m->seeds[idx]);
  return VCS_BLOCK;
}

/* 5 & 6. Atomic bookmark snapshot: outward order, zero-write reuse, no auto checkpoint,
   head/tail/startup retention, interrupted failure leaves previous snapshot intact,
   and bounded shutdown time commits contiguous outward prefix. */
static void test_atomic_snapshot_and_interruption_safety(const char *root) {
  char rdir[1024], idxPath[1152];
  snprintf(rdir, sizeof rdir, "%s/snap-int", root);
  snprintf(idxPath, sizeof idxPath, "%s/index", rdir);
  set_free(4LL << 30, 8LL << 30);

  VcsStore *r = vcs_new(0);
  assert(r);
  vcs_s_set_no_auto_checkpoint(r, 1);
  assert(vcs_s_configure(r, rdir, 512, 1));
  /* 512 MB cap must keep full 24 MiB opening (not drop to 12 MiB due to overhead). */
  assert(vcs_s_capacity_bytes(r) >= 480 * MIB);

  long long fsize = 20LL << 30;
  VcsFile f = make_file(5, fsize, time(NULL));
  assert(vcs_s_begin(r, 1, &f, 0));

  /* Save one-time head (0..24 MiB), tail (last 2 MiB), and startup cue block. */
  unsigned char *buf = malloc(VCS_BLOCK), *chk = malloc(VCS_BLOCK);
  assert(buf && chk);
  for (int i = 0; i < 12; i++) {
    fill_pattern(buf, VCS_BLOCK, (unsigned)(10 + i));
    assert(vcs_s_put(r, 1, (long long)i * VCS_BLOCK, buf, VCS_BLOCK, 1));
  }
  fill_pattern(buf, VCS_BLOCK, 99);
  assert(vcs_s_put(r, 1, fsize - VCS_BLOCK, buf, VCS_BLOCK, 1));
  fill_pattern(buf, VCS_BLOCK, 77);
  assert(vcs_s_put(r, 1, 100 * MIB, buf, 65536, 1)); /* startup cue block */
  assert(vcs_s_has_range(r, 1, 0, 12 * VCS_BLOCK));

  /* Commit Snapshot A: 4 blocks outward from 200 MiB (200, 202, 198, 204 MiB). */
  MockSnap snapA = {
    .offsets = { 200 * MIB, 202 * MIB, 198 * MIB, 204 * MIB },
    .seeds   = { 200, 202, 198, 204 },
    .count   = 4,
    .failAt  = -1,
    .delayMs = 0
  };
  long long w0 = vcs_internal_bytes_written();
  int resA = vcs_s_commit_snapshot(r, 1, 200 * MIB, 600000, mock_snap_fetch, &snapA, snapA.count, 0);
  long long wA = vcs_internal_bytes_written() - w0;
  assert(resA == 4);
  assert(wA >= 4 * VCS_BLOCK && wA < 5 * VCS_BLOCK); /* 4 blocks + 1 atomic index */

  /* Commit Snapshot B overlapping 2 identical blocks (202, 204 MiB) + 2 new blocks (206, 208 MiB).
     Identical blocks MUST be reused with ZERO flash writes, and old 198 & 200 MiB deleted AFTER commit! */
  MockSnap snapB = {
    .offsets = { 204 * MIB, 206 * MIB, 202 * MIB, 208 * MIB },
    .seeds   = { 204, 206, 202, 208 },
    .count   = 4,
    .failAt  = -1,
    .delayMs = 0
  };
  long long w1 = vcs_internal_bytes_written();
  int resB = vcs_s_commit_snapshot(r, 1, 204 * MIB, 620000, mock_snap_fetch, &snapB, snapB.count, 0);
  long long wB = vcs_internal_bytes_written() - w1;
  assert(resB == 4);
  /* Only 2 new blocks written (plus 1 index), strictly less than 3 blocks! */
  assert(wB >= 2 * VCS_BLOCK && wB < 3 * VCS_BLOCK);

  /* Verify old 198 & 200 MiB are gone, new 202..208 MiB + head/tail/cues are all readable! */
  assert(vcs_s_read(r, 1, 198 * MIB, chk, 4096) == 0);
  assert(vcs_s_read(r, 1, 200 * MIB, chk, 4096) == 0);
  for (int i = 0; i < 4; i++) {
    assert(vcs_s_read(r, 1, snapB.offsets[i], chk, VCS_BLOCK) == VCS_BLOCK);
    fill_pattern(buf, VCS_BLOCK, snapB.seeds[i]);
    assert(memcmp(chk, buf, VCS_BLOCK) == 0);
  }
  assert(vcs_s_read(r, 1, 0, chk, VCS_BLOCK) == VCS_BLOCK);
  assert(vcs_s_read(r, 1, fsize - VCS_BLOCK, chk, VCS_BLOCK) == VCS_BLOCK);
  assert(vcs_s_read(r, 1, 100 * MIB, chk, 65536) == 65536);

  /* Interrupted Snapshot C (fetch fails immediately at idx 0): Snapshot B MUST remain 100% intact! */
  MockSnap snapFail = {
    .offsets = { 400 * MIB, 402 * MIB },
    .seeds   = { 400, 402 },
    .count   = 2,
    .failAt  = 0,
    .delayMs = 0
  };
  assert(vcs_s_commit_snapshot(r, 1, 400 * MIB, 900000, mock_snap_fetch, &snapFail, 2, 0) == 0);
  assert(vcs_s_read(r, 1, 204 * MIB, chk, VCS_BLOCK) == VCS_BLOCK);
  assert(vcs_s_read(r, 1, 206 * MIB, chk, VCS_BLOCK) == VCS_BLOCK);

  /* Time-bounded Snapshot D (maxSeconds = 0.05 s, 40 ms per block): commits contiguous outward
     prefix (at least block 0 at 500 MiB, stops before all 6 finish), and survives full restart! */
  MockSnap snapTimed = {
    .offsets = { 500 * MIB, 502 * MIB, 498 * MIB, 504 * MIB, 496 * MIB, 506 * MIB },
    .seeds   = { 500, 502, 498, 504, 496, 506 },
    .count   = 6,
    .failAt  = -1,
    .delayMs = 40
  };
  int resD = vcs_s_commit_snapshot(r, 1, 500 * MIB, 1200000, mock_snap_fetch, &snapTimed, 6, 0.05);
  assert(resD >= 1 && resD < 6);
  assert(vcs_s_end(r, 1, 0));
  vcs_free(r);

  /* Cold reopen from disk: verify Snapshot D's committed prefix + permanent head/tail/cues survived! */
  r = vcs_new(0);
  assert(r && vcs_s_configure(r, rdir, 512, 0));
  VcsFile restored = {0};
  assert(vcs_s_lookup(r, &f.scope, &f.request, &restored) == 2);
  assert(restored.bookmark == 500 * MIB && restored.positionMs == 1200000);
  assert(vcs_s_begin(r, 2, &restored, 1));
  assert(vcs_s_read(r, 2, 500 * MIB, chk, VCS_BLOCK) == VCS_BLOCK);
  fill_pattern(buf, VCS_BLOCK, 500);
  assert(memcmp(chk, buf, VCS_BLOCK) == 0);
  assert(vcs_s_read(r, 2, 0, chk, VCS_BLOCK) == VCS_BLOCK);
  assert(vcs_s_read(r, 2, fsize - VCS_BLOCK, chk, VCS_BLOCK) == VCS_BLOCK);
  assert(vcs_s_read(r, 2, 100 * MIB, chk, 65536) == 65536);

  /* Concurrent reader hammering the exact 500 MiB bookmark block being replaced (tests deadSlot 2->1): */
  ConcCtx sctx = { r, 2, 500 * MIB, buf, 0, 0 };
  pthread_t sr;
  assert(!pthread_create(&sr, NULL, conc_reader, &sctx));
  MockSnap snapE = {
    .offsets = { 600 * MIB, 602 * MIB },
    .seeds   = { 600, 602 },
    .count   = 2,
    .failAt  = -1,
    .delayMs = 0
  };
  assert(vcs_s_commit_snapshot(r, 2, 600 * MIB, 1500000, mock_snap_fetch, &snapE, 2, 0) == 2);
  __atomic_store_n(&sctx.stop, 1, __ATOMIC_RELEASE);
  assert(!pthread_join(sr, NULL));
  assert(vcs_s_read(r, 2, 600 * MIB, chk, VCS_BLOCK) == VCS_BLOCK);
  assert(vcs_s_end(r, 2, 0));
  vcs_free(r);
  free(buf);
  free(chk);
  printf("PASS test_atomic_snapshot_and_interruption_safety (partial prefix=%d/6)\n", resD);
}

/* 7 & 8. Oldest-title-first eviction + 192 MiB internal free floor independent of USB free space. */
static void test_oldest_eviction_and_separate_free_space(const char *root) {
  char rdir[1024], udir[1024];
  snprintf(rdir, sizeof rdir, "%s/evict-int", root);
  snprintf(udir, sizeof udir, "%s/evict-usb", root);
  set_free(4LL << 30, 8LL << 30);

  VcsStore *r = vcs_new(0);
  assert(r);
  vcs_s_set_no_auto_checkpoint(r, 1);
  /* Small 24 MiB ceiling (~10 blocks) so 3 titles trigger oldest-title eviction. */
  assert(vcs_s_configure(r, rdir, 24, 1));
  int64_t now = time(NULL);
  long long fsize = 2LL << 30;

  /* Title 1 (oldest: now - 300): 4 bookmark blocks */
  VcsFile f1 = make_file(11, fsize, now - 300);
  assert(vcs_s_begin(r, 1, &f1, 0));
  MockSnap s1 = { .offsets = { 100*MIB, 102*MIB, 104*MIB, 106*MIB }, .seeds = {1,2,3,4}, .count = 4, .failAt = -1 };
  assert(vcs_s_commit_snapshot(r, 1, 100*MIB, 100000, mock_snap_fetch, &s1, 4, 0) == 4);
  assert(vcs_s_end(r, 1, 0));
  /* Restore Title 1's older timestamp (vcs_s_commit_snapshot sets used=now; test Title 2 newer after sleep or check order). */

  /* Title 2 (newer): 4 bookmark blocks */
  struct timespec pauseTs = { 1, 100000000L };
  nanosleep(&pauseTs, NULL);
  VcsFile f2 = make_file(12, fsize, time(NULL));
  assert(vcs_s_begin(r, 2, &f2, 0));
  MockSnap s2 = { .offsets = { 200*MIB, 202*MIB, 204*MIB, 206*MIB }, .seeds = {5,6,7,8}, .count = 4, .failAt = -1 };
  assert(vcs_s_commit_snapshot(r, 2, 200*MIB, 200000, mock_snap_fetch, &s2, 4, 0) == 4);
  assert(vcs_s_end(r, 2, 0));

  /* Title 3 (newest): 6 bookmark blocks (4 + 4 + 6 = 14 > cap 10) -> MUST evict ALL 4 blocks of Title 1 (oldest) before touching Title 2! */
  nanosleep(&pauseTs, NULL);
  VcsFile f3 = make_file(13, fsize, time(NULL));
  assert(vcs_s_begin(r, 3, &f3, 0));
  MockSnap s3 = { .offsets = { 300*MIB, 302*MIB, 304*MIB, 306*MIB, 308*MIB, 310*MIB }, .seeds = {9,10,11,12,13,14}, .count = 6, .failAt = -1 };
  assert(vcs_s_commit_snapshot(r, 3, 300*MIB, 300000, mock_snap_fetch, &s3, 6, 0) == 6);
  assert(vcs_s_end(r, 3, 0));

  VcsFile out = {0};
  assert(vcs_s_lookup(r, &f1.scope, &f1.request, &out) == 0); /* Title 1 completely evicted! */
  assert(vcs_s_lookup(r, &f2.scope, &f2.request, &out) == 2); /* Title 2 survived! */
  assert(vcs_s_lookup(r, &f3.scope, &f3.request, &out) == 2); /* Title 3 present! */
  /* Verify ALL 4 blocks of Title 2 are still completely intact! */
  assert(vcs_s_begin(r, 4, &f2, 1));
  unsigned char *chk2 = malloc(VCS_BLOCK);
  assert(chk2);
  for (int i = 0; i < 4; i++) assert(vcs_s_read(r, 4, s2.offsets[i], chk2, VCS_BLOCK) == VCS_BLOCK);
  assert(vcs_s_end(r, 4, 0));
  free(chk2);

  /* Internal storage drops below 192 MiB floor, while USB still has 4 GiB free:
     internal store MUST refuse writes, USB store MUST succeed using vcs_usb_free_bytes! */
  set_free(100 * MIB, 4LL << 30);
  VcsStore *u = vcs_new(1);
  assert(u && vcs_s_configure(u, udir, 64, 1));
  assert(vcs_s_lookup(r, &f3.scope, &f3.request, &out) == -1); /* internal blocked below 192 MiB floor */
  VcsFile fu = make_file(14, fsize, time(NULL));
  assert(vcs_s_begin(u, 4, &fu, 0));
  unsigned char *buf = malloc(VCS_BLOCK);
  assert(buf);
  fill_pattern(buf, VCS_BLOCK, 44);
  assert(vcs_s_put(u, 4, 0, buf, VCS_BLOCK, 0));
  assert(vcs_s_end(u, 4, 0));
  vcs_free(u);
  vcs_free(r);
  free(buf);
  printf("PASS test_oldest_eviction_and_separate_free_space\n");
}

/* 9. USB Video Cache = Off (limit 0) wipes USB store without affecting internal resume store. */
static void test_usb_off_keeps_resume_store_active(const char *root) {
  char rdir[1024], udir[1024];
  snprintf(rdir, sizeof rdir, "%s/usboff-int", root);
  snprintf(udir, sizeof udir, "%s/usboff-usb", root);
  set_free(4LL << 30, 8LL << 30);

  VcsStore *r = vcs_new(0);
  VcsStore *u = vcs_new(1);
  assert(r && u);
  vcs_s_set_no_auto_checkpoint(r, 1);
  assert(vcs_s_configure(r, rdir, 512, 1));
  assert(vcs_s_configure_gen(u, udir, 64, 1, "genA"));

  VcsFile f = make_file(19, 2LL << 30, time(NULL));
  unsigned char *buf = malloc(VCS_BLOCK), *chk = malloc(VCS_BLOCK);
  assert(buf && chk);
  fill_pattern(buf, VCS_BLOCK, 88);

  /* Populate both internal resume store and USB rolling store. */
  assert(vcs_s_begin(r, 1, &f, 0));
  assert(vcs_s_put(r, 1, 0, buf, VCS_BLOCK, 1));
  MockSnap s1 = { .offsets = { 100 * MIB }, .seeds = { 88 }, .count = 1, .failAt = -1 };
  assert(vcs_s_commit_snapshot(r, 1, 100 * MIB, 120000, mock_snap_fetch, &s1, 1, 0) == 1);
  assert(vcs_s_end(r, 1, 0));

  assert(vcs_s_begin(u, 1, &f, 0));
  assert(vcs_s_put(u, 1, 0, buf, VCS_BLOCK, 0));
  assert(vcs_s_end(u, 1, 0));
  assert(count_block_files(udir) == 1);

  /* Turn USB Video Cache Off: bump clearGen, configure USB store with limit = 0,
     while internal resume store stays configured with 512 MB and purge = 0. */
  assert(vcs_s_configure(r, rdir, 512, 0));
  assert(vcs_s_configure_gen(u, udir, 0, 0, "genB"));
  assert(count_block_files(udir) == 0);
  VcsFile out = {0};
  assert(vcs_s_lookup(u, &f.scope, &f.request, &out) == -1);
  assert(vcs_s_lookup(r, &f.scope, &f.request, &out) == 2);
  assert(out.bookmark == 100 * MIB && out.positionMs == 120000);

  /* Continue updating internal resume snapshot while USB is Off -> zero USB writes! */
  long long usbBefore = vcs_usb_bytes_written();
  assert(vcs_s_begin(r, 2, &out, 1));
  assert(vcs_s_read(r, 2, 100 * MIB, chk, VCS_BLOCK) == VCS_BLOCK);
  MockSnap s2 = { .offsets = { 140 * MIB }, .seeds = { 99 }, .count = 1, .failAt = -1 };
  assert(vcs_s_commit_snapshot(r, 2, 140 * MIB, 240000, mock_snap_fetch, &s2, 1, 0) == 1);
  assert(vcs_s_end(r, 2, 0));
  assert(vcs_usb_bytes_written() == usbBefore);

  vcs_free(u);
  vcs_free(r);
  free(buf);
  free(chk);
  printf("PASS test_usb_off_keeps_resume_store_active\n");
}

int main(int argc, char **argv) {
  assert(argc == 2);
  test_wi011_concurrent_reads_and_writes(argv[1]);
  test_separate_write_counters(argv[1]);
  test_clear_gen_any_mismatch_wipes(argv[1]);
  test_legacy_migration_cleanup(argv[1]);
  test_atomic_snapshot_and_interruption_safety(argv[1]);
  test_oldest_eviction_and_separate_free_space(argv[1]);
  test_usb_off_keeps_resume_store_active(argv[1]);
  printf("ALL PHASE 4 TESTS PASSED\n");
  return 0;
}
